#pragma once
// URL handoff between the Mac and Windows: the pure logic (no OS calls, unit tested by wsm_notify_tests).
//
// Wire format: guest -> host `U <base64(url)>` (open this on Windows);
//              host -> guest `OPENURL <base64(url)>` (open this on the Mac).
// A URL from either side is untrusted text: only http, https, mailto and tel may cross, nothing that
// names a file, a script or an app-specific scheme, and never faster than a person could click.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // base64 helpers

namespace wsm::runtime::lk {

inline constexpr size_t kMaxUrlLength = 2048;

enum class UrlCheck { Ok, Empty, TooLong, BadChars, BadScheme, Unc, NoHost };

inline const char* check_name(UrlCheck c) {
    switch (c) {
        case UrlCheck::Ok: return "ok"; case UrlCheck::Empty: return "empty"; case UrlCheck::TooLong: return "too-long";
        case UrlCheck::BadChars: return "bad-characters"; case UrlCheck::BadScheme: return "scheme-not-allowed";
        case UrlCheck::Unc: return "unc-path"; case UrlCheck::NoHost: return "no-host";
    }
    return "?";
}

inline std::string lower(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }

struct ParsedUrl { std::string scheme, host, normalized; };

// Allowlist check. Leading/trailing whitespace is trimmed, everything else must already be a clean URL.
inline UrlCheck check_url(const std::string& raw, ParsedUrl* out = nullptr) {
    size_t a = raw.find_first_not_of(" \t\r\n"), b = raw.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return UrlCheck::Empty;
    std::string u = raw.substr(a, b - a + 1);
    if (u.size() > kMaxUrlLength) return UrlCheck::TooLong;
    if (u.rfind("\\\\", 0) == 0 || u.rfind("//", 0) == 0) return UrlCheck::Unc;
    for (unsigned char c : u) if (c < 0x21 || c == 0x7f || c == '\\' || c == '<' || c == '>' || c == '"' || c == '`')   // no spaces: must be percent-encoded
        return UrlCheck::BadChars;
    size_t colon = u.find(':');
    if (colon == std::string::npos || colon == 0 || colon > 10) return UrlCheck::BadScheme;
    std::string scheme = lower(u.substr(0, colon));
    for (unsigned char c : scheme) if (!(std::isalnum(c) || c == '+' || c == '-' || c == '.')) return UrlCheck::BadScheme;
    if (scheme != "http" && scheme != "https" && scheme != "mailto" && scheme != "tel") return UrlCheck::BadScheme;
    std::string host;
    if (scheme == "http" || scheme == "https") {
        if (u.compare(colon, 3, "://") != 0) return UrlCheck::NoHost;
        size_t s = colon + 3, e = u.find_first_of("/?#", s);
        std::string auth = u.substr(s, e == std::string::npos ? std::string::npos : e - s);
        if (auth.find('@') != std::string::npos) {                    // user:pass@host is how phishing links hide the real host
            return UrlCheck::NoHost;
        }
        size_t pc = auth.rfind(':');                                  // strip :port (not inside [v6])
        if (pc != std::string::npos && auth.find(']', pc) == std::string::npos) auth.resize(pc);
        host = lower(auth);
        if (host.empty()) return UrlCheck::NoHost;
    }
    if (out) { out->scheme = scheme; out->host = host; out->normalized = scheme + u.substr(colon); }
    return UrlCheck::Ok;
}

// ---------------------------------------------------------------- rules (mirrors the guest link-rules.json)

enum class Target { Mac, Windows };
struct LinkRule { std::string match; Target target = Target::Mac; bool operator==(const LinkRule&) const = default; };

struct LinkSettings {
    std::vector<LinkRule> rules;
    Target def = Target::Windows;                 // where a Mac link with no matching rule opens
    bool mac_to_windows = false;                  // `U` lines from the Mac are honoured at all (off until the user opts in)
    std::vector<std::string> ask_first;           // hosts that need a confirmation click before opening on Windows
    bool operator==(const LinkSettings&) const = default;
};

// "github.com" matches github.com and any subdomain; "*.example.com" only subdomains; an exact host
// starting with "=" matches that host only. Case-insensitive.
inline bool host_matches(const std::string& pattern_in, const std::string& host_in) {
    std::string p = lower(pattern_in), h = lower(host_in);
    if (p.empty() || h.empty()) return false;
    if (p[0] == '=') return h == p.substr(1);
    if (p.rfind("*.", 0) == 0) { std::string suf = p.substr(1); return h.size() > suf.size() && h.compare(h.size() - suf.size(), suf.size(), suf) == 0; }
    if (h == p) return true;
    return h.size() > p.size() && h.compare(h.size() - p.size() - 1, p.size() + 1, "." + p) == 0;
}

inline const char* target_name(Target t) { return t == Target::Mac ? "mac" : "windows"; }

// Where should `url` open? First matching rule wins, else the default. Non-web URLs (mailto, tel) use the default.
inline Target route(const LinkSettings& s, const ParsedUrl& u) {
    for (auto& r : s.rules) if (host_matches(r.match, u.host)) return r.target;
    return s.def;
}
inline bool needs_confirmation(const LinkSettings& s, const ParsedUrl& u) {
    for (auto& h : s.ask_first) if (host_matches(h, u.host)) return true;
    return false;
}

inline std::string link_settings_to_json(const LinkSettings& s) {
    std::string o = "{\"rules\":[";
    for (size_t i = 0; i < s.rules.size(); ++i)
        o += std::string(i ? "," : "") + "{\"match\":" + mj::quote(s.rules[i].match) + ",\"target\":\"" + target_name(s.rules[i].target) + "\"}";
    o += std::string("],\"default\":\"") + target_name(s.def) + "\",\"mac_to_windows\":" + (s.mac_to_windows ? "true" : "false") + ",\"ask_first\":[";
    for (size_t i = 0; i < s.ask_first.size(); ++i) o += std::string(i ? "," : "") + mj::quote(s.ask_first[i]);
    return o + "]}";
}

inline bool valid_pattern(const std::string& p) {
    if (p.empty() || p.size() > 253) return false;
    for (unsigned char c : p) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '*' || c == '=')) return false;
    return true;
}

// Accepts the guest link-rules.json shape {rules:[{match,target}], default} plus our extra keys.
inline bool link_settings_from_json(const std::string& text, const LinkSettings& base, LinkSettings& out) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    LinkSettings s = base;
    if (auto* a = v.get("rules"); a && a->is_arr()) {
        s.rules.clear();
        for (auto& r : a->a) {
            if (!r.is_obj() || s.rules.size() >= 500) continue;
            std::string m = r.str("match"), t = lower(r.str("target"));
            if (!valid_pattern(m) || (t != "mac" && t != "windows")) continue;
            s.rules.push_back({lower(m), t == "mac" ? Target::Mac : Target::Windows});
        }
    }
    std::string d = lower(v.str("default"));
    if (d == "mac") s.def = Target::Mac; else if (d == "windows") s.def = Target::Windows;
    s.mac_to_windows = v.boolean("mac_to_windows", s.mac_to_windows);
    if (auto* a = v.get("ask_first"); a && a->is_arr()) {
        s.ask_first.clear();
        for (auto& r : a->a) if (r.is_str() && valid_pattern(r.s) && s.ask_first.size() < 200) s.ask_first.push_back(lower(r.s));
    }
    out = std::move(s);
    return true;
}

// ---------------------------------------------------------------- gate: rate limit + loop guard

enum class Direction { MacToWindows, WindowsToMac };
enum class OpenVerdict { Open, Ask, Refused, RateLimited, Loop, Disabled };

inline const char* open_verdict_name(OpenVerdict v) {
    switch (v) { case OpenVerdict::Open: return "open"; case OpenVerdict::Ask: return "ask"; case OpenVerdict::Refused: return "refused";
                 case OpenVerdict::RateLimited: return "rate-limited"; case OpenVerdict::Loop: return "loop"; case OpenVerdict::Disabled: return "disabled"; }
    return "?";
}

// Loop guard: a URL we just sent one way must not be accepted coming back the other way (a Mac browser
// that forwards to Windows that forwards to the Mac ...) for kLoopWindowMs; and any URL is refused if it
// was opened more than kRepeat times in the window.
class OpenGate {
public:
    static constexpr int64_t kLoopWindowMs = 30000;
    static constexpr int kPerMinute = 10;

    OpenVerdict decide(const LinkSettings& s, Direction dir, const std::string& url, int64_t now_ms, ParsedUrl* parsed = nullptr) {
        ParsedUrl p;
        if (check_url(url, &p) != UrlCheck::Ok) return OpenVerdict::Refused;
        if (parsed) *parsed = p;
        if (dir == Direction::MacToWindows && !s.mac_to_windows) return OpenVerdict::Disabled;
        prune(now_ms);
        const std::string key = p.normalized;
        for (auto& r : recent_) {
            if (r.key != key) continue;
            if (r.dir != dir) return OpenVerdict::Loop;                              // bounced back
            if (now_ms - r.at < 1500) return OpenVerdict::Loop;                      // double fire
        }
        int in_min = 0;
        for (auto& r : recent_) if (now_ms - r.at < 60000) ++in_min;
        if (in_min >= kPerMinute) return OpenVerdict::RateLimited;
        if (dir == Direction::MacToWindows && needs_confirmation(s, p)) return OpenVerdict::Ask;
        recent_.push_back({key, dir, now_ms});
        return OpenVerdict::Open;
    }
    // After the user said yes to an "Ask".
    void accepted(Direction dir, const std::string& url, int64_t now_ms) {
        ParsedUrl p; if (check_url(url, &p) == UrlCheck::Ok) recent_.push_back({p.normalized, dir, now_ms});
    }
private:
    struct Rec { std::string key; Direction dir; int64_t at; };
    void prune(int64_t now) { while (!recent_.empty() && now - recent_.front().at >= 60000) recent_.pop_front(); }
    std::deque<Rec> recent_;
};

// ---------------------------------------------------------------- commands and protocol

inline std::string openurl_command(const std::string& url) { return "OPENURL " + nt::b64_encode_str(url); }

inline bool parse_url_line(const std::string& payload, std::string& url) {
    if (payload.size() > kMaxUrlLength * 2) return false;
    return nt::b64_decode_strict(payload, url) && !url.empty();
}

// Protocol handler: wsm-open:<percent-encoded url> or wsm-open://<url>. The result still goes through check_url.
inline std::string percent_decode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && std::isxdigit(static_cast<unsigned char>(s[i + 1])) && std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            o.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16))); i += 2;
        } else o.push_back(s[i]);
    }
    return o;
}
inline std::string percent_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o.push_back(static_cast<char>(c));
        else { o.push_back('%'); o.push_back(hex[c >> 4]); o.push_back(hex[c & 15]); }
    }
    return o;
}
inline bool parse_open_protocol(const std::string& uri, std::string& url) {
    if (uri.rfind("wsm-open:", 0) != 0) return false;
    std::string rest = uri.substr(9);
    if (rest.rfind("//", 0) == 0) rest = rest.substr(2);
    url = percent_decode(rest);
    while (!url.empty() && url.back() == '/' && url.find("://") == std::string::npos) url.pop_back();
    return !url.empty();
}

}  // namespace wsm::runtime::lk
