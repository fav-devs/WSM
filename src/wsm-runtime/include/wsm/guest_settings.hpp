#pragma once
// The Mac's WSM switches from Windows (docs/wsm-menu.md): the commands the daemon runs in macOS for
// GET/POST /api/guest/settings, and the check of what comes back. OS-free; tests/wsm_app_library_tests.cpp.
//
// The guest side is `~/bin/wsmg settings` (src/wsm-guest/wsmg/wsmg). The host never interprets IDs: any
// lowercase word goes through, quoted, and wsmg refuses what it does not know (exit 2), so a newer payload's
// settings show up without a host change. What the guest prints is rebuilt from known fields only.
#include <string>

#include "wsm/guest_app_path.hpp"
#include "wsm/mini_json.hpp"

namespace wsm::runtime::guest_settings {

inline constexpr int kNoWsmg = 199;     // ~/bin/wsmg missing: no guest payload
inline constexpr int kOldWsmg = 198;    // wsmg without `settings`: an older payload
inline constexpr size_t kMaxItems = 32, kMaxChoices = 8, kMaxText = 300, kMaxOutput = 16 * 1024;

// An ID, a value or an action: a lowercase letter, then lowercase letters, digits or '-', at most 32.
inline bool valid_word(const std::string& s) {
    if (s.empty() || s.size() > 32 || s[0] < 'a' || s[0] > 'z') return false;
    for (char c : s) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

namespace detail {
inline std::string wsmg(const std::string& args) {
    return "W=\"$HOME/bin/wsmg\"\n[ -x \"$W\" ] || exit " + std::to_string(kNoWsmg) +
           "\n\"$W\" commands 2>/dev/null | grep -qx settings || exit " + std::to_string(kOldWsmg) + "\n\"$W\" settings" + args + "\n";
}
}  // namespace detail

inline std::string read_command() { return detail::wsmg(" --json"); }
// Callers check valid_word first; the words are quoted all the same.
inline std::string set_command(const std::string& id, const std::string& value) {
    return detail::wsmg(" set " + guest_shell_quote(id) + " " + guest_shell_quote(value));
}
inline std::string run_command(const std::string& action) { return detail::wsmg(" run " + guest_shell_quote(action)); }

// The last non-empty line of wsmg's output ("wsmg: settings: unknown setting 'x'"), without the "wsmg: " prefix.
inline std::string last_line(const std::string& out) {
    std::string t = out;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
    const auto p = t.find_last_of('\n');
    std::string l = p == std::string::npos ? t : t.substr(p + 1);
    if (l.rfind("wsmg: ", 0) == 0) l = l.substr(6);
    return l.size() > kMaxText ? l.substr(0, kMaxText) : l;
}

// HTTP status and message for a failed guest run.
inline int status_for(int rc) {
    return rc == kNoWsmg || rc == kOldWsmg || rc == 3 ? 409 : rc == 2 ? 400 : rc < 0 ? 504 : 500;
}
inline std::string error_for(int rc, const std::string& out) {
    if (rc == kNoWsmg) return "WSM's tools are not installed on the Mac yet (the guest payload installs them when macOS connects)";
    if (rc == kOldWsmg) return "the Mac's WSM tools are too old for settings: update the guest payload";
    if (rc < 0) return "macOS did not answer";
    const std::string l = last_line(out);
    if (!l.empty()) return l;
    return rc == 2 ? "unknown setting or value" : rc == 3 ? "not available on this Mac" : "the Mac reported an error (code " + std::to_string(rc) + ")";
}

namespace detail {
inline std::string text(const mj::Value& o, const char* k) {
    std::string s = o.str(k);
    if (s.size() > kMaxText) s = s.substr(0, kMaxText);
    return s;
}
}  // namespace detail

// `wsmg settings --json` -> {"settings":[...],"actions":[...]} with only known fields and sane values.
// Entries with a bad ID or kind are dropped; no settings array at all is an error.
inline bool sanitize(const std::string& guest_json, std::string& out, std::string& err) {
    mj::Value v;
    if (!mj::parse(guest_json, v) || !v.is_obj()) { err = "the Mac's answer is not JSON"; return false; }
    const mj::Value* s = v.get("settings");
    if (!s || !s->is_arr()) { err = "the Mac's answer has no settings"; return false; }
    std::string o = "{\"settings\":[";
    size_t n = 0;
    for (const auto& e : s->a) {
        if (n >= kMaxItems) break;
        if (!e.is_obj()) continue;
        const std::string id = e.str("id"), kind = e.str("kind"), value = e.str("value");
        if (!valid_word(id) || (kind != "toggle" && kind != "choice")) continue;
        std::string ch = "[";
        size_t nc = 0;
        if (const mj::Value* c = e.get("choices"); c && c->is_arr() && kind == "choice")
            for (const auto& x : c->a) if (x.is_str() && valid_word(x.s) && nc < kMaxChoices) ch += std::string(nc++ ? "," : "") + mj::quote(x.s);
        if (kind == "choice" && nc == 0) continue;
        o += std::string(n++ ? "," : "") + "{\"id\":" + mj::quote(id) + ",\"kind\":" + mj::quote(kind) + ",\"title\":" +
             mj::quote(detail::text(e, "title")) + ",\"detail\":" + mj::quote(detail::text(e, "detail")) + ",\"value\":" +
             mj::quote(valid_word(value) ? value : "unavailable") + ",\"choices\":" + ch + "]}";
    }
    o += "],\"actions\":[";
    n = 0;
    if (const mj::Value* a = v.get("actions"); a && a->is_arr())
        for (const auto& e : a->a) {
            if (n >= kMaxItems) break;
            if (!e.is_obj() || !valid_word(e.str("id"))) continue;
            o += std::string(n++ ? "," : "") + "{\"id\":" + mj::quote(e.str("id")) + ",\"title\":" + mj::quote(detail::text(e, "title")) +
                 ",\"detail\":" + mj::quote(detail::text(e, "detail")) + "}";
        }
    out = o + "]}";
    return true;
}

}  // namespace wsm::runtime::guest_settings
