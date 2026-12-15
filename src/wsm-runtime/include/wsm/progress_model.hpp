// Mac download progress on the Windows taskbar (docs/taskbar-progress.md), host side, the pure part (no
// Win32; unit-tested on Linux in tests/wsm_progress_tests.cpp).
//
// The guest's `wsm_apps watch` follows the file progress macOS publishes in ~/Downloads and sends
// "P <b64(json)>": {"v":1,"active":N,"permille":P,"bundle":"<app>"}. The host shows it on the taskbar
// buttons of that app's windows (ITaskbarList3::SetProgressState / SetProgressValue). The guest sends the
// same state again every 10 s while active; a bar not heard about for kStaleMs is cleared, so a guest
// that stops (or a lost idle line) never leaves a bar behind.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "wsm/mac_apps_model.hpp"   // HostWindow, bundle_valid
#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"     // base64

namespace wsm::runtime::macprogress {

constexpr size_t kMaxJson = 1024;
constexpr int64_t kStaleMs = 30000;

struct Report {
    int active = 0;      // downloads in progress; 0 = idle
    int permille = 0;    // 0..1000, or -1 when no active download knows its size
    std::string bundle;  // the app the downloads belong to ("" = not known)
};

// A P payload (base64). nullopt when it is not one; a bad bundle id is dropped, not fatal.
inline std::optional<Report> parse(const std::string& b64) {
    std::string json;
    if (b64.size() > kMaxJson * 2 || !nt::b64_decode_strict(b64, json) || json.size() > kMaxJson) return std::nullopt;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.num("v", 0) != 1) return std::nullopt;
    const double a = v.num("active", -1), p = v.num("permille", 0);
    if (!(a >= 0 && a <= 1e6) || !(p >= -1e9 && p <= 1e9)) return std::nullopt;
    Report r;
    r.active = static_cast<int>(a);
    if (r.active == 0) return r;
    r.permille = p < 0 ? -1 : p > 1000 ? 1000 : static_cast<int>(p);
    r.bundle = v.str("bundle");
    if (!r.bundle.empty() && !macapps::bundle_valid(r.bundle)) r.bundle.clear();
    return r;
}

enum class State { None, Indeterminate, Normal };   // TBPF_NOPROGRESS, TBPF_INDETERMINATE, TBPF_NORMAL
struct Bar {
    State state = State::None;
    int permille = 0;   // with Normal
    bool operator==(const Bar& o) const { return state == o.state && permille == o.permille; }
    bool operator!=(const Bar& o) const { return !(*this == o); }
};

inline Bar bar_for(const Report& r) {
    if (r.active <= 0) return {};
    if (r.permille < 0) return {State::Indeterminate, 0};
    return {State::Normal, r.permille};
}

// Which taskbar buttons show which bar; changes() is diffed against what was applied (as BadgeTracker).
class Tracker {
public:
    struct Change { uint64_t wid = 0; Bar bar; };

    void on_report(Report r, int64_t now_ms) { last_ = std::move(r); at_ms_ = now_ms; have_ = true; }
    void clear() { have_ = false; }   // the guest went away: the next changes() clears every bar
    bool active(int64_t now_ms) const { return current(now_ms).state != State::None; }

    std::vector<Change> changes(const std::vector<macapps::HostWindow>& windows, int64_t now_ms) {
        const Bar want = current(now_ms);
        std::vector<Change> out;
        std::map<uint64_t, Bar> next;
        for (const auto& w : windows) {
            const Bar b = want.state != State::None && !last_.bundle.empty() && w.bundle == last_.bundle ? want : Bar{};
            auto it = applied_.find(w.wid);
            const Bar before = it == applied_.end() ? Bar{} : it->second;
            if (b != before) out.push_back({w.wid, b});
            if (b.state != State::None) next[w.wid] = b;
        }
        applied_ = std::move(next);   // a window that is gone takes its bar with it
        return out;
    }

private:
    Bar current(int64_t now_ms) const {
        if (!have_) return {};
        const int64_t age = now_ms - at_ms_;
        if (age > kStaleMs || age < -kStaleMs) return {};
        return bar_for(last_);
    }
    Report last_;
    int64_t at_ms_ = 0;
    bool have_ = false;
    std::map<uint64_t, Bar> applied_;
};

}  // namespace wsm::runtime::macprogress
