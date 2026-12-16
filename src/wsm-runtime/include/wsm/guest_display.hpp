#pragma once
// The Mac's screen size for window mode (docs/window-mode-resize.md): pure logic, no OS calls, unit tested
// by wsm_guest_display_tests. reims-graphics-pci fixes its resolution when the VM starts (macOS is offered a
// single mode, see scripts/set-guest-display.ps1), so the setting is applied through the VM's extra QEMU
// arguments at the next start, like the second display.
//
// Why it matters: with a 1920x1080 Mac screen on a 2560x1440 monitor at 100 % every Mac window is drawn at
// 1920-wide-screen pixel density and the Windows window cannot be bigger than that screen; at the monitor's
// own resolution one Mac pixel is one Windows pixel (no resampling: sharp text, nothing to scale).
//
// Modes (runtime/config/guest-display.json, Settings > Mac display; GET/POST /api/vm/guest-display):
//   auto     the largest Windows monitor: its pixels at 100-124 % scaling (pixel-exact), its size in points at
//            125-174 % (shown at the Windows scale, as before), its pixels at 175 % and more (macOS may use
//            its HiDPI 2x mode there; the host reads the frame density and stays pixel-exact either way)
//   device   no resolution argument: the device default (1920x1080)
//   1080p / 1440p / 4k   fixed 1920x1080, 2560x1440, 3840x2160
//   hidpi    twice the monitor's size in points (supersampled; sharpest, but 4x the pixels to capture)
//   custom   width x height
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"

namespace wsm::runtime::gd {

inline constexpr int kMinW = 1024, kMinH = 640, kMaxDim = 8192;
inline constexpr int kDeviceW = 1920, kDeviceH = 1080;   // reims-graphics-pci's default

struct Settings {
    std::string mode = "auto";
    int width = 0, height = 0;          // custom only
    bool operator==(const Settings&) const = default;
};

inline const std::vector<std::string>& modes() {
    static const std::vector<std::string> m{"auto", "device", "1080p", "1440p", "4k", "hidpi", "custom"};
    return m;
}
inline bool valid_mode(const std::string& m) { return std::find(modes().begin(), modes().end(), m) != modes().end(); }

struct Monitor {
    int width = 0, height = 0;          // physical pixels
    float scale = 1.0f;                 // Windows display scaling (dpi / 96)
    bool primary = false;
    int x = 0, y = 0;                   // top-left on the virtual desktop (physical pixels); only the arrangement uses it
};

struct Choice {
    int width = 0, height = 0;          // 0 x 0: the device default (no argument)
    std::string why;
};

// Even sizes in range (the frame buffer wants a multiple of 8 bytes per row; odd sizes help nobody).
inline int fit_dim(int v, int lo) { return std::clamp(v, lo, kMaxDim) / 2 * 2; }

// The monitor the Mac screen is sized for: the largest by pixels (as match_monitor_size does).
inline const Monitor* largest(const std::vector<Monitor>& mons) {
    const Monitor* best = nullptr;
    for (const Monitor& m : mons)
        if (m.width > 0 && m.height > 0 && (!best || 1ll * m.width * m.height > 1ll * best->width * best->height)) best = &m;
    return best;
}

inline Choice resolve(const Settings& s, const std::vector<Monitor>& mons) {
    auto fixed = [](int w, int h, const char* why) { return Choice{fit_dim(w, kMinW), fit_dim(h, kMinH), why}; };
    if (s.mode == "device") return {0, 0, "device default"};
    if (s.mode == "1080p") return fixed(1920, 1080, "1080p");
    if (s.mode == "1440p") return fixed(2560, 1440, "1440p");
    if (s.mode == "4k") return fixed(3840, 2160, "4k");
    if (s.mode == "custom") {
        if (s.width <= 0 || s.height <= 0) return {0, 0, "custom size missing: device default"};
        return fixed(s.width, s.height, "custom");
    }
    const Monitor* m = largest(mons);
    if (!m) return {0, 0, "no monitor found: device default"};
    const float k = std::clamp(m->scale, 1.0f, 4.0f);
    if (s.mode == "hidpi")
        return fixed(static_cast<int>(std::lround(2 * m->width / k)), static_cast<int>(std::lround(2 * m->height / k)),
                     "hidpi: twice the monitor's size in points");
    if (k < 1.245f) return fixed(m->width, m->height, "auto: the monitor's pixels (1:1)");
    if (k < 1.745f)
        return fixed(static_cast<int>(std::lround(m->width / k)), static_cast<int>(std::lround(m->height / k)),
                     "auto: the monitor's size in points (shown at the Windows scale)");
    return fixed(m->width, m->height, "auto: the monitor's pixels (HiDPI if macOS uses 2x)");
}

// QEMU arguments for the choice ("" = device default). `-global` sets the property on the device reims-ctl creates.
inline std::string extra_args(const Choice& c) {
    if (c.width <= 0 || c.height <= 0) return {};
    return "-global reims-graphics-pci.resolution=" + std::to_string(c.width) + "x" + std::to_string(c.height);
}

// The resolution vm.toml's extra args ask for now (0 x 0: none, the device default).
inline void current_from_args(const std::string& all, int& w, int& h) {
    w = h = 0;
    const std::string key = "reims-graphics-pci.resolution=";
    const size_t at = all.find(key);
    if (at == std::string::npos) return;
    size_t i = at + key.size();
    auto num = [&](int& out) {
        long v = 0; size_t start = i;
        while (i < all.size() && all[i] >= '0' && all[i] <= '9' && i - start < 6) v = v * 10 + (all[i++] - '0');
        out = i > start ? static_cast<int>(v) : 0;
        return i > start;
    };
    int a = 0, b = 0;
    if (!num(a) || i >= all.size() || all[i] != 'x') return;
    ++i;
    if (!num(b)) return;
    w = a; h = b;
}
// vm.toml must be rewritten for this choice (runtime_host checks before a VM start).
inline bool args_need_update(const std::string& all, const Choice& c) {
    int w = 0, h = 0;
    current_from_args(all, w, h);
    return w != c.width || h != c.height;
}

inline std::string to_json(const Settings& s) {
    return "{\"mode\":\"" + s.mode + "\",\"width\":" + std::to_string(s.width) + ",\"height\":" + std::to_string(s.height) + "}";
}
inline bool from_json(const std::string& text, const Settings& base, Settings& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    Settings s = base;
    const std::string m = v.str("mode", s.mode);
    if (!valid_mode(m)) return false;
    s.mode = m;
    s.width = static_cast<int>(std::clamp(v.num("width", s.width), 0.0, static_cast<double>(kMaxDim)));
    s.height = static_cast<int>(std::clamp(v.num("height", s.height), 0.0, static_cast<double>(kMaxDim)));
    if (s.mode != "custom") s.width = s.height = 0;
    out = s;
    return true;
}

// GET /api/vm/guest-display: the setting, what it resolves to on these monitors, what the VM runs with,
// and whether a restart of the Mac is needed for it to apply.
inline std::string status_json(const Settings& s, const Choice& c, int cur_w, int cur_h, const std::vector<Monitor>& mons) {
    std::string j = "{\"setting\":" + to_json(s) + ",\"resolved\":{\"width\":" + std::to_string(c.width) +
                    ",\"height\":" + std::to_string(c.height) + ",\"why\":\"" + c.why + "\"},\"current\":{\"width\":" +
                    std::to_string(cur_w) + ",\"height\":" + std::to_string(cur_h) + "},\"restart_required\":" +
                    ((cur_w != c.width || cur_h != c.height) ? "true" : "false") + ",\"monitors\":[";
    for (size_t i = 0; i < mons.size(); ++i) {
        char b[96];
        std::snprintf(b, sizeof b, "%s{\"width\":%d,\"height\":%d,\"scale\":%.2f,\"primary\":%s}", i ? "," : "", mons[i].width,
                      mons[i].height, mons[i].scale, mons[i].primary ? "true" : "false");
        j += b;
    }
    j += "],\"modes\":[";
    for (size_t i = 0; i < modes().size(); ++i) j += (i ? ",\"" : "\"") + modes()[i] + "\"";
    return j + "]}";
}

} // namespace wsm::runtime::gd
