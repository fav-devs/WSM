// The Mac's watchdog state on the Windows side (docs/guest-watchdog.md), the pure part (no Win32; unit-tested on
// Linux in tests/wsm_guest_integration_tests.cpp).
//
// The guest's watchdog (wsm-agent watchdog) sends "G <b64(json)>" when its summary changes (at most every 2 minutes, at once when
// the level changes) and every 10 minutes otherwise: {"v":1,"level":"ok|warn|alert","summary":"...","updated":<unix
// s>,"load1":<n>,"ncpu":<n>}. wsmd keeps the latest and adds it to GET /api/vm/status as "watchdog", which
// `wsm status` prints (and the Manager can show). Its notifications come separately, as ordinary N lines.
#pragma once
#include <cstdint>
#include <optional>
#include <string>

#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // b64_decode_strict

namespace wsm::runtime::macwatch {

constexpr size_t kMaxJson = 2048;
constexpr size_t kMaxSummary = 400;
// Older than this (no G line for 30 minutes, three missed heartbeats) the state is shown as stale.
constexpr int64_t kStaleMs = 30 * 60 * 1000;

struct Report {
    std::string level;     // ok | warn | alert
    std::string summary;   // one line, e.g. "crash loop: com.apple.bluetoothd restarted 20 times in 10 min"
    double load1 = 0;
    int ncpu = 0;
    int64_t updated = 0;   // the guest's clock (unix seconds)
};

namespace detail {
// One line of valid UTF-8 without control characters, at most n bytes (not cut inside a character).
inline std::string clean_line(const std::string& s, size_t n) {
    std::string o;
    size_t i = 0;
    while (i < s.size() && o.size() < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool ok = len > 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (!ok) { i++; continue; }
        if (len == 1 && (c < 0x20 || c == 0x7f)) { o.push_back(' '); i++; continue; }
        if (o.size() + len > n) break;
        o.append(s, i, len);
        i += len;
    }
    return o;
}
}  // namespace detail

// A G payload (base64). nullopt when it is not one.
inline std::optional<Report> parse(const std::string& b64) {
    std::string json;
    if (b64.size() > kMaxJson * 2 || !nt::b64_decode_strict(b64, json) || json.size() > kMaxJson) return std::nullopt;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.num("v", 0) != 1) return std::nullopt;
    Report r;
    r.level = v.str("level");
    if (r.level != "ok" && r.level != "warn" && r.level != "alert") return std::nullopt;
    r.summary = detail::clean_line(v.str("summary"), kMaxSummary);
    const double l = v.num("load1", 0), n = v.num("ncpu", 0), u = v.num("updated", 0);
    r.load1 = l >= 0 && l < 1e6 ? l : 0;
    r.ncpu = n >= 0 && n < 4096 ? static_cast<int>(n) : 0;
    r.updated = u > 0 && u < 1e11 ? static_cast<int64_t>(u) : 0;
    return r;
}

class Tracker {
public:
    void on_report(Report r, int64_t now_ms) { last_ = std::move(r); at_ms_ = now_ms; have_ = true; }
    void on_line(const std::string& b64, int64_t now_ms) {
        if (auto r = parse(b64)) on_report(std::move(*r), now_ms); else ++bad_;
    }
    bool have() const { return have_; }
    const Report& last() const { return last_; }
    unsigned bad_lines() const { return bad_; }
    // The "watchdog" member of GET /api/vm/status: null before the first report. The last report is kept while the
    // guest is away (it tells what happened before it went), with its age.
    std::string json(int64_t now_ms) const {
        if (!have_) return "null";
        const int64_t age = now_ms >= at_ms_ ? now_ms - at_ms_ : 0;
        return "{\"level\":" + mj::quote(last_.level) + ",\"summary\":" + mj::quote(last_.summary) +
               ",\"age_ms\":" + std::to_string(age) + ",\"stale\":" + (age > kStaleMs ? "true" : "false") + "}";
    }

private:
    Report last_;
    int64_t at_ms_ = 0;
    bool have_ = false;
    unsigned bad_ = 0;
};

}  // namespace wsm::runtime::macwatch
