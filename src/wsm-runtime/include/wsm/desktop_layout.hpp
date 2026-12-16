#pragma once
// Desktop mode geometry: where the macOS framebuffer is drawn inside a Windows client area, and the
// reverse mapping of a Windows pointer position to the guest's absolute pointer axes. Pure functions
// (unit tested by wsm_desktop_tests); no OS dependencies.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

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
    // Whole pixels only: a fractional destination rectangle makes the edge texels blend with the bars.
    const float w = std::round(src_w * scale), h = std::round(src_h * scale);
    return {std::floor((client_w - w) / 2), std::floor((client_h - h) / 2), w, h};
}

// ------------------------------------------------------------------ resampling filter
enum class Filter {
    Auto,       // picks per frame: Nearest for 1x / whole-number scales, Bicubic for upscales, Lanczos for downscales
    Nearest,    // pixel-exact (only sharp at whole-number scales)
    Bilinear,   // the GPU's own filter (soft)
    Bicubic,    // Catmull-Rom, 4x4 taps: sharp, little ringing
    Lanczos,    // Lanczos-3, 6x6 taps: sharpest, a little ringing
};
inline bool parse_filter(const std::string& s, Filter& out) {
    if (s == "auto") out = Filter::Auto;
    else if (s == "nearest") out = Filter::Nearest;
    else if (s == "bilinear") out = Filter::Bilinear;
    else if (s == "bicubic") out = Filter::Bicubic;
    else if (s == "lanczos") out = Filter::Lanczos;
    else return false;
    return true;
}
inline const char* filter_name(Filter f) {
    switch (f) { case Filter::Auto: return "auto"; case Filter::Nearest: return "nearest"; case Filter::Bilinear: return "bilinear";
                 case Filter::Bicubic: return "bicubic"; default: return "lanczos"; }
}
// The filter actually used for a source drawn into `d` (never Auto). A whole-number ratio (1x, 2x, ...)
// on both axes means every source pixel becomes an exact block, so Nearest is lossless and crisp.
inline Filter resolve_filter(Filter f, const Dest& d, int src_w, int src_h) {
    if (f != Filter::Auto) return f;
    if (d.w <= 0 || d.h <= 0 || src_w <= 0 || src_h <= 0) return Filter::Bilinear;
    const float rx = d.w / src_w, ry = d.h / src_h;
    auto whole = [](float r) { return r >= 1.0f && std::fabs(r - std::round(r)) < 0.002f; };
    if (whole(rx) && whole(ry)) return Filter::Nearest;
    if (rx < 1.0f || ry < 1.0f) return Filter::Lanczos;
    return Filter::Bicubic;
}
inline float clamp_sharpen(float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; }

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


// ------------------------------------------------------------------ monitors and span
struct Rect { int x = 0, y = 0, w = 0, h = 0; };

// "all" -> every monitor; "0,2" -> those indices (0-based, EnumDisplayMonitors order); "" / "none" -> empty.
// Returns false for anything else. Out-of-range indices are dropped by the caller (the count is not known here).
inline bool parse_monitor_set(const std::string& s, std::vector<int>& out, bool& all) {
    out.clear(); all = false;
    if (s.empty() || s == "none") return true;
    if (s == "all") { all = true; return true; }
    size_t i = 0;
    while (i < s.size()) {
        size_t j = i;
        while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
        if (j == i || j - i > 2) return false;
        out.push_back(std::stoi(s.substr(i, j - i)));
        if (j < s.size()) { if (s[j] != ',' || j + 1 == s.size()) return false; ++j; }
        i = j;
    }
    return true;
}

// Bounding box of the chosen monitors in virtual-screen pixels. Gaps/steps in the arrangement stay black.
inline Rect union_rect(const std::vector<Rect>& rects) {
    if (rects.empty()) return {};
    int l = rects[0].x, t = rects[0].y, r = rects[0].x + rects[0].w, b = rects[0].y + rects[0].h;
    for (const auto& q : rects) { l = std::min(l, q.x); t = std::min(t, q.y); r = std::max(r, q.x + q.w); b = std::max(b, q.y + q.h); }
    return {l, t, r - l, b - t};
}

// Guest framebuffer size that maps 1:1 onto a window of this size. Macs want even sizes; the vGPU
// takes 1..65535 per axis (reims-graphics-pci `resolution`). Out-of-range input is clamped.
inline Rect recommended_guest_size(int win_w, int win_h) {
    auto even = [](int v) { return std::clamp(v, 640, 7680) & ~1; };
    return {0, 0, even(win_w), even(win_h)};
}

// ------------------------------------------------------------------ fullscreen toolbar
// A macOS-style floating bar at the top edge of a fullscreen Desktop window. Pure geometry and timing; the
// window code draws it and acts on the button ids.
enum class TbButton : int { ExitFullscreen = 0, Scale, Monitor, Keyboard, Screenshot, Settings, Close, Count };
constexpr int kTbCount = static_cast<int>(TbButton::Count);

struct ToolbarLayout {
    Rect bar;                                   // the whole pill, in monitor-local pixels (window-relative origin)
    std::array<Rect, kTbCount> btn{};           // button rectangles relative to the bar
};

// `ui` = UI scale in percent (100 = 96 dpi). Widths per button are fixed so the bar never jumps when a label changes.
inline ToolbarLayout toolbar_layout(int area_w, int ui) {
    static constexpr int kW[kTbCount] = {150, 112, 112, 124, 96, 96, 70};   // at 100 %
    const int pad = 8 * ui / 100, gap = 4 * ui / 100, bh = 36 * ui / 100;
    ToolbarLayout l;
    int total = 2 * pad;
    for (int i = 0; i < kTbCount; ++i) total += kW[i] * ui / 100 + (i ? gap : 0);
    total = std::min(total, std::max(area_w - 16, 100));
    l.bar = {(area_w - total) / 2, 10 * ui / 100, total, bh + 2 * pad};
    int x = pad;
    for (int i = 0; i < kTbCount; ++i) { l.btn[i] = {x, pad, kW[i] * ui / 100, bh}; x += kW[i] * ui / 100 + gap; }
    return l;
}
// Button under a point (relative to the bar's top-left), or -1.
inline int toolbar_hit(const ToolbarLayout& l, int x, int y) {
    for (int i = 0; i < kTbCount; ++i) {
        const Rect& r = l.btn[i];
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) return i;
    }
    return -1;
}
inline int toolbar_focus_step(int cur, int dir) { return ((cur + dir) % kTbCount + kTbCount) % kTbCount; }

// When the bar is shown/hidden. Time is in milliseconds from any monotonic clock.
class ToolbarVisibility {
public:
    static constexpr int64_t kDwellMs = 350;     // pointer must rest on the top edge row this long (menu bar clicks never trigger it)
    static constexpr int64_t kHideMs = 2000;     // idle time after which the bar hides
    struct In { int64_t now = 0; bool at_top_edge = false; bool over_bar = false; bool button_down = false; };
    bool update(const In& in) {
        if (in.at_top_edge && !in.button_down) { if (!dwell_) dwell_ = in.now; }
        else dwell_ = 0;
        if (!visible_) {
            if (dwell_ && in.now - dwell_ >= kDwellMs) { visible_ = true; last_ = in.now; }
        } else if (in.over_bar || kb_ || in.at_top_edge) last_ = in.now;
        else if (in.now - last_ >= kHideMs) visible_ = false;
        return visible_;
    }
    void show(int64_t now, bool keyboard) { visible_ = true; kb_ = keyboard; last_ = now; dwell_ = 0; }
    void hide() { visible_ = false; kb_ = false; dwell_ = 0; }
    void touch(int64_t now) { last_ = now; }
    bool visible() const { return visible_; }
    bool keyboard() const { return kb_; }
private:
    bool visible_ = false, kb_ = false;
    int64_t dwell_ = 0, last_ = 0;
};

// Mac-Mode present path ("exclusive" / independent flip). Pure so it is unit-tested on Linux
// (wsm_desktop_tests); desktop_window.cpp (Windows) sets DXGI flags from the result.
//
// We reach "Hardware: Independent Flip" (PresentMon's term) with a borderless-fullscreen, flip-model
// swap chain whose back buffer matches the output exactly, presented with tearing allowed and sync
// interval 0 -- NOT by SetFullscreenState (legacy exclusive, which is fragile on multi-monitor and
// fights Alt-Tab). The app itself cannot observe DWM's final verdict; that is what the owner checks
// with PresentMon. plan_present only decides the flags; present_mode_label describes the intent.
struct PresentPlan {
    bool flip_model = true;       // always FLIP_DISCARD here
    bool allow_tearing = false;   // swap chain gets DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; Present uses DXGI_PRESENT_ALLOW_TEARING
    unsigned sync_interval = 0;   // Present() sync interval
};

// exclusive: Mac Mode was asked for. tearing_supported: the adapter reports DXGI_FEATURE_PRESENT_ALLOW_TEARING.
// fullscreen: borderless-fullscreen (not a normal window). match_output: back buffer == monitor-native size.
inline PresentPlan plan_present(bool exclusive, bool tearing_supported, bool fullscreen, bool match_output) {
    PresentPlan p;
    p.flip_model = true;
    const bool independent = exclusive && tearing_supported && fullscreen && match_output;
    p.allow_tearing = independent;
    p.sync_interval = 0;   // the rootless path already presents at interval 0; independent flip just adds tearing
    return p;
}

// Human-readable summary for `wsm desktop --status`. "candidate" because only PresentMon/DXGI frame
// stats confirm DWM actually promoted it to an independent flip.
inline std::string present_mode_label(bool exclusive, bool flip_model, bool allow_tearing,
                                      bool fullscreen, bool match_output) {
    std::string s = flip_model ? "flip-discard" : "bitblt";
    if (!exclusive) return s + ", composed (DWM)";
    if (allow_tearing && fullscreen && match_output) return s + ", independent-flip candidate (tearing)";
    if (fullscreen && match_output) return s + ", flip candidate (no tearing support)";
    return s + ", composed (preconditions unmet)";
}

} // namespace wsm::runtime::desktop
