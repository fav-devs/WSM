#pragma once
// JSON contract of POST /api/desktop (docs/desktop-mode.md) and a tiny parser for it. Flat objects only.
#include "wsm/desktop_input.hpp"
#include "wsm/desktop_layout.hpp"

#include <cctype>
#include <cstdlib>
#include <optional>
#include <string>

namespace wsm::runtime::desktop {

struct Request {
    std::string action = "open";           // open | close | toggle
    std::optional<int> monitor;            // null / missing = the monitor under the cursor
    std::string scale = "fit";             // fit | fill | integer | native
    bool borderless = true;                // true = fullscreen, false = normal window
    std::string modifiers = "windows";     // windows | mac
    bool capture_keys = true;
    bool guest_cursor = false;
    bool match_resolution = false;
    bool restart_for_profile = false;      // resource profiles: allow a clean restart of macOS to get the desktop profile
    std::string filter = "auto";           // auto | nearest | bilinear | bicubic | lanczos
    double sharpen = 0.0;                  // 0..1
    std::string span;                      // "" (off) | "all" | "0,2": one window across those monitors (implies fullscreen)
    bool toolbar = true;                   // auto-hiding toolbar in fullscreen
    bool extra_displays = true;            // use the extra Mac displays of the second-display setting (docs/multi-display.md); ignored with span
    bool exclusive = false;                // Mac Mode: borderless independent-flip present (tearing allowed), bypasses DWM composition
};

namespace detail {
// Position of the value after "key": (skipping spaces), or npos.
inline size_t value_pos(const std::string& j, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t k = j.find(needle);
    if (k == std::string::npos) return std::string::npos;
    k += needle.size();
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    if (k >= j.size() || j[k] != ':') return std::string::npos;
    ++k;
    while (k < j.size() && std::isspace(static_cast<unsigned char>(j[k]))) ++k;
    return k < j.size() ? k : std::string::npos;
}
inline bool get_string(const std::string& j, const std::string& key, std::string& out, bool& present) {
    const size_t p = value_pos(j, key);
    present = false;
    if (p == std::string::npos) return true;
    present = true;
    if (j[p] != '"') return false;
    const size_t e = j.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = j.substr(p + 1, e - p - 1);
    return true;
}
inline bool get_bool(const std::string& j, const std::string& key, bool& out) {
    const size_t p = value_pos(j, key);
    if (p == std::string::npos) return true;
    if (j.compare(p, 4, "true") == 0) { out = true; return true; }
    if (j.compare(p, 5, "false") == 0) { out = false; return true; }
    return false;
}
} // namespace detail

// Returns false with `err` set for malformed or unknown values (the caller answers 400).
inline bool parse_request(const std::string& body, Request& r, std::string& err) {
    r = {};
    bool present = false;
    if (body.find('{') == std::string::npos) { err = "body must be a JSON object"; return false; }
    if (!detail::get_string(body, "action", r.action, present)) { err = "action must be a string"; return false; }
    if (r.action != "open" && r.action != "close" && r.action != "toggle") { err = "action must be open, close or toggle"; return false; }
    if (!detail::get_string(body, "scale", r.scale, present)) { err = "scale must be a string"; return false; }
    ScaleMode sm;
    if (!parse_scale(r.scale, sm)) { err = "scale must be fit, fill, integer or native"; return false; }
    if (!detail::get_string(body, "modifiers", r.modifiers, present)) { err = "modifiers must be a string"; return false; }
    ModifierMode mm;
    if (!parse_modifier_mode(r.modifiers, mm)) { err = "modifiers must be windows or mac"; return false; }
    if (!detail::get_bool(body, "borderless", r.borderless) || !detail::get_bool(body, "capture_keys", r.capture_keys) ||
        !detail::get_bool(body, "guest_cursor", r.guest_cursor) || !detail::get_bool(body, "match_resolution", r.match_resolution) ||
        !detail::get_bool(body, "restart_for_profile", r.restart_for_profile)) {
        err = "borderless, capture_keys, guest_cursor, match_resolution and restart_for_profile must be true or false";
        return false;
    }
    if (!detail::get_string(body, "filter", r.filter, present)) { err = "filter must be a string"; return false; }
    Filter fl;
    if (!parse_filter(r.filter, fl)) { err = "filter must be auto, nearest, bilinear, bicubic or lanczos"; return false; }
    if (!detail::get_string(body, "span", r.span, present)) { err = "span must be a string (\"all\" or a list like \"0,2\")"; return false; }
    { std::vector<int> v; bool all = false; if (!parse_monitor_set(r.span, v, all)) { err = "span must be \"all\" or a comma-separated list of monitor numbers"; return false; } }
    if (!detail::get_bool(body, "toolbar", r.toolbar)) { err = "toolbar must be true or false"; return false; }
    if (!detail::get_bool(body, "exclusive", r.exclusive)) { err = "exclusive must be true or false"; return false; }
    if (!detail::get_bool(body, "extra_displays", r.extra_displays)) { err = "extra_displays must be true or false"; return false; }
    const size_t sp = detail::value_pos(body, "sharpen");
    if (sp != std::string::npos) {
        char* end = nullptr;
        const double v = std::strtod(body.c_str() + sp, &end);
        if (end == body.c_str() + sp || !(v >= 0.0 && v <= 1.0)) { err = "sharpen must be a number from 0 to 1"; return false; }
        r.sharpen = v;
    }
    const size_t p = detail::value_pos(body, "monitor");
    if (p != std::string::npos && body.compare(p, 4, "null") != 0) {
        char* end = nullptr;
        const long v = std::strtol(body.c_str() + p, &end, 10);
        if (end == body.c_str() + p || v < 0 || v > 64) { err = "monitor must be null or a number from 0 to 64"; return false; }
        r.monitor = static_cast<int>(v);
    }
    return true;
}

} // namespace wsm::runtime::desktop
