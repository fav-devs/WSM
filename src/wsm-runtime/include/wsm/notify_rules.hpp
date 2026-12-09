#pragma once
// Mac notifications -> Windows toasts: the pure logic (no OS calls, unit tested by wsm_notify_tests).
//
// Wire format (guest -> host, one line on the guest agent channel, see docs/notifications.md):
//   N <base64(json)>   json = {id, bundle, app, title, subtitle, body, time_iso, icon_png_b64?}
// Host -> guest:  NOTIFY_ACK <id>   (the host has finished with that notification, shown or dropped)
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "wsm/mini_json.hpp"

namespace wsm::runtime::nt {

// ---------------------------------------------------------------- base64

inline bool b64_decode_strict(const std::string& in, std::string& out) {
    static int T[256]; static bool init = false;
    if (!init) {
        for (int& v : T) v = -1;
        const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(a[i])] = i;
        init = true;
    }
    out.clear();
    int val = 0, bits = -8; size_t pad = 0;
    for (unsigned char c : in) {
        if (c == '\r' || c == '\n' || c == ' ') continue;
        if (c == '=') { ++pad; continue; }
        if (pad || T[c] < 0) return false;                 // data after padding, or not base64
        val = (val << 6) + T[c]; bits += 6;
        if (bits >= 0) { out.push_back(static_cast<char>((val >> bits) & 0xFF)); bits -= 8; }
    }
    return pad <= 2;
}

inline std::string b64_encode_str(const std::string& in) {
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; int val = 0, bits = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c; bits += 8;
        while (bits >= 0) { out.push_back(a[(val >> bits) & 0x3F]); bits -= 6; }
    }
    if (bits > -6) out.push_back(a[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

// ---------------------------------------------------------------- the event

struct Notification {
    std::string id, bundle, app, title, subtitle, body, time_iso;
    std::string icon_png;          // decoded PNG bytes, may be empty
};

inline constexpr size_t kMaxLineBytes = 512 * 1024;     // the whole `N` line
inline constexpr size_t kMaxIconBytes = 256 * 1024;
inline constexpr size_t kMaxFieldChars = 1024;          // toast text is clipped by Windows anyway

// Control characters out, length bounded (at a UTF-8 boundary).
inline std::string clip(const std::string& s, size_t max = kMaxFieldChars) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '\n' || c == '\t') o.push_back(' ');
        else if (c >= 0x20 && c != 0x7f) o.push_back(static_cast<char>(c));
        if (o.size() >= max) break;
    }
    while (!o.empty() && (static_cast<unsigned char>(o.back()) & 0xC0) == 0x80) o.pop_back();   // dangling continuation
    if (!o.empty() && static_cast<unsigned char>(o.back()) >= 0xC0) o.pop_back();               // cut lead byte
    return o;
}

// `line` is the text after "N ". False (and `err`) for anything malformed; never throws.
inline bool parse_notify_line(const std::string& line, Notification& out, std::string& err) {
    if (line.size() > kMaxLineBytes) { err = "line too long"; return false; }
    std::string json;
    if (!b64_decode_strict(line, json)) { err = "bad base64"; return false; }
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) { err = "bad json"; return false; }
    Notification n;
    n.id = clip(v.str("id"), 128);
    n.bundle = clip(v.str("bundle"), 256);
    n.app = clip(v.str("app"), 128);
    n.title = clip(v.str("title"));
    n.subtitle = clip(v.str("subtitle"));
    n.body = clip(v.str("body"));
    n.time_iso = clip(v.str("time_iso"), 40);
    if (n.title.empty() && n.body.empty() && n.subtitle.empty()) { err = "empty notification"; return false; }
    if (n.id.empty()) { err = "missing id"; return false; }
    if (n.app.empty()) n.app = n.bundle;
    std::string icon_b64 = v.str("icon_png_b64");
    if (!icon_b64.empty() && icon_b64.size() < kMaxIconBytes * 2) {
        std::string png;
        // Only keep it if it really is a PNG.
        if (b64_decode_strict(icon_b64, png) && png.size() >= 8 && png.size() <= kMaxIconBytes &&
            png.compare(0, 4, "\x89PNG") == 0) n.icon_png = std::move(png);
    }
    out = std::move(n);
    return true;
}

// ---------------------------------------------------------------- settings

enum class AppMode { Default, Mute, Silent };   // Silent: toast without sound

struct AppRule { std::string bundle; AppMode mode = AppMode::Mute; bool operator==(const AppRule&) const = default; };

struct Settings {
    bool enabled = false;                    // OFF by default: a Mac's notifications are private
    bool respect_focus_assist = true;
    bool show_body = true;                   // false: toast says "New notification" (screen-share privacy)
    int rate_per_minute = 20;                // global cap
    int rate_per_app_per_minute = 6;
    std::vector<AppRule> apps;               // per-app rules
    bool operator==(const Settings&) const = default;
};

inline const char* mode_name(AppMode m) { return m == AppMode::Mute ? "mute" : m == AppMode::Silent ? "silent" : "default"; }
inline AppMode mode_from(const std::string& s) { return s == "mute" ? AppMode::Mute : s == "silent" ? AppMode::Silent : AppMode::Default; }

inline std::string settings_to_json(const Settings& s) {
    std::string o = std::string("{\"enabled\":") + (s.enabled ? "true" : "false") +
        ",\"respect_focus_assist\":" + (s.respect_focus_assist ? "true" : "false") +
        ",\"show_body\":" + (s.show_body ? "true" : "false") +
        ",\"rate_per_minute\":" + std::to_string(s.rate_per_minute) +
        ",\"rate_per_app_per_minute\":" + std::to_string(s.rate_per_app_per_minute) + ",\"apps\":[";
    for (size_t i = 0; i < s.apps.size(); ++i)
        o += std::string(i ? "," : "") + "{\"bundle\":" + mj::quote(s.apps[i].bundle) + ",\"mode\":\"" + mode_name(s.apps[i].mode) + "\"}";
    return o + "]}";
}

// Lenient: unknown/missing fields keep `base` values, numbers are clamped. Rejects non-objects.
inline bool settings_from_json(const std::string& text, const Settings& base, Settings& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    Settings s = base;
    s.enabled = v.boolean("enabled", s.enabled);
    s.respect_focus_assist = v.boolean("respect_focus_assist", s.respect_focus_assist);
    s.show_body = v.boolean("show_body", s.show_body);
    s.rate_per_minute = static_cast<int>(std::clamp(v.num("rate_per_minute", s.rate_per_minute), 1.0, 120.0));
    s.rate_per_app_per_minute = static_cast<int>(std::clamp(v.num("rate_per_app_per_minute", s.rate_per_app_per_minute), 1.0, 60.0));
    if (auto* a = v.get("apps"); a && a->is_arr()) {
        s.apps.clear();
        std::set<std::string> seen;
        for (auto& r : a->a) {
            if (!r.is_obj()) continue;
            std::string b = clip(r.str("bundle"), 256);
            if (b.empty() || !seen.insert(b).second || s.apps.size() >= 200) continue;
            s.apps.push_back({b, mode_from(r.str("mode", "mute"))});
        }
    }
    out = std::move(s);
    return true;
}

// ---------------------------------------------------------------- decision

enum class Verdict { Show, ShowSilent, Disabled, Muted, Duplicate, RateLimited, FocusAssist };

inline const char* verdict_name(Verdict v) {
    switch (v) {
        case Verdict::Show: return "show"; case Verdict::ShowSilent: return "show-silent";
        case Verdict::Disabled: return "disabled"; case Verdict::Muted: return "muted";
        case Verdict::Duplicate: return "duplicate"; case Verdict::RateLimited: return "rate-limited";
        case Verdict::FocusAssist: return "focus-assist";
    }
    return "?";
}
inline bool is_shown(Verdict v) { return v == Verdict::Show || v == Verdict::ShowSilent; }

// Remembers recent ids and recent delivery times. Time is passed in (ms), so tests are deterministic.
class Gate {
public:
    // `focus_assist_active`: Windows says "do not disturb right now" (or false when unknown).
    Verdict decide(const Settings& s, const Notification& n, int64_t now_ms, bool focus_assist_active) {
        if (!s.enabled) return Verdict::Disabled;
        if (seen_.count(n.id)) return Verdict::Duplicate;
        remember(n.id);
        AppMode mode = AppMode::Default;
        for (auto& r : s.apps) if (r.bundle == n.bundle) { mode = r.mode; break; }
        if (mode == AppMode::Mute) return Verdict::Muted;
        if (s.respect_focus_assist && focus_assist_active) return Verdict::FocusAssist;
        prune(global_, now_ms); prune(per_app_[n.bundle], now_ms);
        auto& app = per_app_[n.bundle];
        if (static_cast<int>(global_.size()) >= s.rate_per_minute || static_cast<int>(app.size()) >= s.rate_per_app_per_minute)
            return Verdict::RateLimited;
        global_.push_back(now_ms); app.push_back(now_ms);
        return mode == AppMode::Silent ? Verdict::ShowSilent : Verdict::Show;
    }
private:
    static void prune(std::deque<int64_t>& q, int64_t now) { while (!q.empty() && now - q.front() >= 60000) q.pop_front(); }
    void remember(const std::string& id) {
        seen_.insert(id); order_.push_back(id);
        while (order_.size() > 512) { seen_.erase(order_.front()); order_.pop_front(); }
    }
    std::set<std::string> seen_;
    std::deque<std::string> order_;
    std::deque<int64_t> global_;
    std::map<std::string, std::deque<int64_t>> per_app_;
};

// What the toast should say. With show_body off the content never reaches Windows' notification log.
struct ToastText { std::string app, title, line2, line3; };
inline ToastText toast_text(const Settings& s, const Notification& n) {
    ToastText t;
    t.app = n.app;
    if (!s.show_body) { t.title = n.app.empty() ? "New notification" : n.app; t.line2 = "New notification"; return t; }
    t.title = !n.title.empty() ? n.title : n.app;
    if (!n.subtitle.empty()) { t.line2 = n.subtitle; t.line3 = n.body; }
    else t.line2 = n.body;
    return t;
}

// Protocol URL a toast click activates: wsm-app:<bundle>. Only [A-Za-z0-9._-] bundle ids are accepted.
inline bool valid_bundle_id(const std::string& b) {
    if (b.empty() || b.size() > 256) return false;
    for (unsigned char c : b) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
inline std::string click_uri(const std::string& bundle) { return valid_bundle_id(bundle) ? "wsm-app:" + bundle : std::string(); }
inline bool parse_click_uri(const std::string& uri, std::string& bundle) {
    if (uri.rfind("wsm-app:", 0) != 0) return false;
    std::string b = uri.substr(8);
    while (!b.empty() && (b.back() == '/' || b.back() == '\\')) b.pop_back();
    while (!b.empty() && b.front() == '/') b.erase(b.begin());
    if (!valid_bundle_id(b)) return false;
    bundle = b;
    return true;
}

inline std::string ack_command(const std::string& id) { return "NOTIFY_ACK " + id; }

}  // namespace wsm::runtime::nt
