#pragma once
// macos_glass.hpp - "Visual effects (Liquid Glass and transparency)" in WSM's macOS VM, set from Windows. Pure C++20
// (the guest call, the settings file and the log are passed in), so tests/bus/wsm_glass_settings_tests.cpp runs it on
// Linux. Built like macos_sip.hpp, without SIP's informed-choice gate: the default (full) is what the user wants.
//
// The Mac side is `~/bin/wsmg glass status --json | on | off` (the guest payload, docs/guest-bundle.md): it sets
// Reduce Transparency in macOS (com.apple.universalaccess) and in every iOS simulator device. Its last stdout line is
//   {"setting":"full","macos":"full","simulators":3,"simulators_reduced":0}
// Apps pick it up when they are reopened; wsmd never restarts anything for it.
//
// Settings: runtime\config\macos.json {"transparency": "full"|"reduced"}, default full. The same file holds SIP's
// keys (macos_sip.hpp): each side ignores the other's keys when reading, and macos_file_json keeps them when saving.
//
//   Controller::get             the "transparency" object of GET /api/settings/macos (read live while macOS runs)
//   Controller::post            POST {"transparency":"full"|"reduced"}: stores it, applies it now if macOS runs
//   Controller::on_guest_ready  at each connection: applies the setting when the guest's differs
//   handle_settings             GET/POST /api/settings/macos for SIP and this together (wsmd calls it)
//   cli::glass_command          `wsm glass [status] [--json] | on | off`
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

#include "guest_tool.hpp"
#include "macos_sip.hpp"
#include "mini_json.hpp"

namespace wsm::runtime::glass {

struct Settings {
    std::string transparency = "full";   // "full" (Liquid Glass) | "reduced" (Reduce Transparency on)
};

inline bool valid_mode(const std::string& m) { return m == "full" || m == "reduced"; }

inline std::string settings_json(const Settings& s) { return "{\"transparency\":" + mj::quote(s.transparency) + "}"; }

// macos.json back into `s`. SIP's keys are not ours and are skipped. Returns "" or what is wrong (`s` unchanged).
inline std::string merge_settings(Settings& s, const std::string& json) {
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return "expected a JSON object";
    Settings n = s;
    for (const auto& [k, val] : v.o) {
        if (k == "transparency") {
            if (!val.is_str() || !valid_mode(val.s)) return "transparency must be \"full\" or \"reduced\"";
            n.transparency = val.s;
        } else if (k != "sip" && k != "sip_acknowledged") {
            return "unknown key: " + k;
        }
    }
    s = n;
    return "";
}

// macos.json after one side saved: `update` is sip::settings_json or settings_json, `existing` the file as it is
// (empty or broken: the defaults, as wsmd read it). The other side's keys stay as they were.
inline std::string macos_file_json(const std::string& existing, const std::string& update) {
    sip::Settings s;
    Settings g;
    sip::merge_settings(s, existing);
    merge_settings(g, existing);
    sip::merge_settings(s, update);
    merge_settings(g, update);
    return "{\"sip\":" + mj::quote(s.sip) + ",\"sip_acknowledged\":" + (s.acknowledged ? "true" : "false") +
           ",\"transparency\":" + mj::quote(g.transparency) + "}";
}

// A POST body: exactly {"transparency":"full"|"reduced"}.
inline std::string parse_request(const std::string& body, std::string& mode) {
    mj::Value v;
    if (!mj::parse(body, v) || !v.is_obj()) return "expected a JSON object like {\"transparency\":\"full\"}";
    if (v.o.size() != 1 || v.o[0].first != "transparency") return "the body is {\"transparency\":\"full\"} or {\"transparency\":\"reduced\"}";
    const mj::Value& m = v.o[0].second;
    if (!m.is_str() || !valid_mode(m.s)) return "transparency must be \"full\" or \"reduced\"";
    mode = m.s;
    return "";
}

// ---- The guest's side ----

// The commands for the guest exec channel. Runs as the user (no sudo). kNoWsmg when the payload is not installed.
inline std::string guest_command(const std::string& args) {
    return "[ -x \"$HOME/bin/wsmg\" ] || exit " + std::to_string(guesttool::kNoWsmg) + "; \"$HOME/bin/wsmg\" glass " + args;
}
inline std::string status_command() { return guest_command("status --json"); }
inline std::string set_command(const std::string& mode) {
    return mode == "full" ? guest_command("on") : mode == "reduced" ? guest_command("off") : std::string();
}

inline constexpr uint32_t kStatusTimeoutMs = 20000;
inline constexpr uint32_t kSetTimeoutMs = 60000;   // every simulator device, booted ones through simctl spawn

// Why there is no guest state, or why a change did not happen. Names are the API's "problem" values.
enum class Problem { None, NotRunning, Checking, NoWsmg, OldPayload, Unreachable, Failed };
inline const char* problem_name(Problem p) {
    switch (p) {
        case Problem::None: return "none";
        case Problem::NotRunning: return "not_running";
        case Problem::Checking: return "checking";
        case Problem::NoWsmg: return "no_wsmg";
        case Problem::OldPayload: return "old_payload";
        case Problem::Unreachable: return "unreachable";
        case Problem::Failed: return "failed";
    }
    return "failed";
}

struct GuestStatus {
    std::string setting;           // the guest's setting file: full | reduced
    std::string macos;             // reduceTransparency in macOS: full | reduced | unknown
    int simulators = 0;            // simulator devices with a data dir
    int simulators_reduced = 0;    // of those, the ones with transparency reduced
};

struct Reply {
    Problem problem = Problem::Failed;
    bool have_status = false;   // `status` holds what the guest said
    GuestStatus status;
    std::string detail;         // the guest's error text, for the note
};

namespace detail {
inline bool count(const mj::Value& v, const char* key, int& out) {
    const mj::Value* n = v.get(key);
    if (!n) { out = 0; return true; }
    if (n->t != mj::Value::T::Num || n->n < 0 || n->n > 1000000 || std::floor(n->n) != n->n) return false;
    out = static_cast<int>(n->n);
    return true;
}
inline Problem common_code(int rc) {
    if (rc == guesttool::kNoWsmg || rc == 127) return Problem::NoWsmg;   // 127: wsmg found its payload broken
    if (rc < 0 || rc == 255) return Problem::Unreachable;                // ssh failed or the timeout ended it
    return Problem::None;
}
// The last line that is not the JSON object (wsmg glass prints that last even when it fails: exit 1, the setting file
// could not be saved), for the note.
inline std::string message(const std::string& out) {
    size_t end = out.size();
    while (end > 0) {
        size_t start = out.rfind('\n', end - 1);
        start = start == std::string::npos ? 0 : start + 1;
        const std::string line = sip::detail::clean(out.substr(start, end - start));
        if (!line.empty() && line[0] != '{') return line;
        if (start == 0) break;
        end = start - 1;
    }
    return "";
}
// The status object, if `out` ends with one that is the contract's.
inline bool status_object(const std::string& out, GuestStatus& g, bool& had_object) {
    mj::Value v;
    had_object = sip::detail::last_object(out, v);
    if (!had_object || !v.get("setting")) return false;
    GuestStatus n;
    n.setting = v.str("setting");
    n.macos = v.str("macos", "unknown");
    if (!valid_mode(n.setting) || !(valid_mode(n.macos) || n.macos == "unknown")) return false;
    if (!count(v, "simulators", n.simulators) || !count(v, "simulators_reduced", n.simulators_reduced)) return false;
    if (n.simulators_reduced > n.simulators) n.simulators_reduced = n.simulators;
    g = n;
    return true;
}
// A small JSON writer for what mj parsed (`wsm glass --json` prints the "transparency" object alone).
inline std::string to_json(const mj::Value& v) {
    switch (v.t) {
        case mj::Value::T::Null: return "null";
        case mj::Value::T::Bool: return v.b ? "true" : "false";
        case mj::Value::T::Num: {
            if (std::floor(v.n) == v.n && std::fabs(v.n) < 1e15) return std::to_string(static_cast<long long>(v.n));
            char b[32];
            std::snprintf(b, sizeof(b), "%.17g", v.n);
            return b;
        }
        case mj::Value::T::Str: return mj::quote(v.s);
        case mj::Value::T::Arr: {
            std::string o = "[";
            for (size_t i = 0; i < v.a.size(); ++i) o += (i ? "," : "") + to_json(v.a[i]);
            return o + "]";
        }
        case mj::Value::T::Obj: {
            std::string o = "{";
            for (size_t i = 0; i < v.o.size(); ++i) o += (i ? "," : "") + mj::quote(v.o[i].first) + ":" + to_json(v.o[i].second);
            return o + "}";
        }
    }
    return "null";
}
}  // namespace detail

// `wsmg glass status --json`: its exit code and output (stdout and stderr) as the guest exec returned them.
inline Reply parse_status(int rc, const std::string& out) {
    Reply r;
    GuestStatus g;
    bool obj = false;
    if (detail::status_object(out, g, obj)) {
        if (rc == 0) {
            r.problem = Problem::None;
            r.have_status = true;
            r.status = g;
            return r;
        }
    }
    if (Problem p = detail::common_code(rc); p != Problem::None) {
        r.problem = p;
        r.detail = detail::message(out);
        return r;
    }
    if (obj) {   // exit 1: the setting file could not be saved (the JSON line is still printed)
        r.problem = Problem::Failed;
        r.detail = rc == 0 ? "unexpected answer from wsmg glass status" : detail::message(out);
        return r;
    }
    // No JSON: a payload from before `wsmg glass` (wsmg's "unknown command").
    r.problem = Problem::OldPayload;
    r.detail = sip::detail::last_line(out);
    return r;
}

// `wsmg glass on|off`: it prints the status object after the change too.
inline Reply parse_set(int rc, const std::string& out) {
    Reply r;
    GuestStatus g;
    bool obj = false;
    const bool have = detail::status_object(out, g, obj);
    if (rc == 0) {
        r.problem = Problem::None;
        r.have_status = have;
        if (have) r.status = g;
        return r;
    }
    r.detail = detail::message(out);
    if (Problem p = detail::common_code(rc); p != Problem::None) r.problem = p;
    else if (rc == 2 && !obj) r.problem = Problem::OldPayload;   // wsmg's "unknown command: glass"
    else r.problem = Problem::Failed;
    return r;
}

// At connect: the mode to set in the guest, or "" for nothing.
inline std::string connect_action(const Settings& s, const Reply& r) {
    if (r.problem != Problem::None || !r.have_status || r.status.setting == s.transparency) return "";
    return s.transparency;
}

inline std::string guest_json(const GuestStatus& g) {
    return "{\"setting\":" + mj::quote(g.setting) + ",\"macos\":" + mj::quote(g.macos) + ",\"simulators\":" +
           std::to_string(g.simulators) + ",\"simulators_reduced\":" + std::to_string(g.simulators_reduced) + "}";
}

inline const char* mode_words(const std::string& m) {
    return m == "reduced" ? "reduced transparency" : "full visual effects (Liquid Glass)";
}

inline std::string problem_text(Problem p, const std::string& detail) {
    const std::string tail = detail.empty() ? std::string(".") : " (" + detail + ").";
    switch (p) {
        case Problem::None: case Problem::NotRunning: return "";
        case Problem::Checking: return "WSM is reading or changing visual effects in macOS right now: ask again in a moment.";
        case Problem::NoWsmg:
        case Problem::OldPayload: return "The WSM tools in macOS are too old for this setting: run a guest update.";
        case Problem::Unreachable: return "macOS did not answer.";
        case Problem::Failed: return "Reading or changing visual effects in macOS failed" + tail;
    }
    return "";
}

// pending: the guest is known to have another setting, or (not known) a choice was made that no guest read confirmed.
inline bool is_pending(const Settings& s, const std::string& known_setting, bool changed) {
    return known_setting.empty() ? changed : known_setting != s.transparency;
}

// The "transparency" object of GET and POST, from the setting, the last guest reply and whether macOS is up now.
inline std::string view_json(const Settings& s, const Reply& r, bool up, const std::string& known_setting, bool changed) {
    const bool live = up && r.have_status;
    const bool pending = is_pending(s, known_setting, changed);
    const Problem problem = up ? r.problem : Problem::NotRunning;
    std::string note = problem_text(problem, r.detail);
    if (!note.empty() && problem != Problem::Checking && pending) note += " WSM tries again when macOS next starts.";
    if (note.empty()) {
        if (!up) {
            note = pending ? std::string("macOS is not running. When it next starts, WSM sets ") + mode_words(s.transparency) + "."
                           : "macOS is not running.";
        } else if (!live) {
            note = "";
        } else if (r.status.setting != s.transparency) {
            note = std::string("macOS has ") + mode_words(r.status.setting) + "; WSM sets " + mode_words(s.transparency) +
                   " when macOS next starts (choose again here to set it now).";
        } else if (r.status.macos != "unknown" && r.status.macos != s.transparency) {
            note = s.transparency == "full"
                       ? "macOS kept Reduce Transparency on: turn it off in System Settings > Accessibility > Display."
                       : "macOS kept Reduce Transparency off: turn it on in System Settings > Accessibility > Display.";
        } else {
            note = std::string("macOS has ") + mode_words(s.transparency) + ".";
            const int odd = s.transparency == "full" ? r.status.simulators_reduced : r.status.simulators - r.status.simulators_reduced;
            if (odd > 0)
                note += " " + std::to_string(odd) + " simulator device" + (odd == 1 ? " is" : "s are") +
                        " not set yet; WSM sets them when they next boot.";
        }
    }
    return "{\"setting\":" + mj::quote(s.transparency) + ",\"guest\":" + (live ? guest_json(r.status) : std::string("null")) +
           ",\"pending\":" + (pending ? "true" : "false") + ",\"problem\":" + mj::quote(problem_name(problem)) +
           ",\"note\":" + mj::quote(note) + "}";
}

// wsmd's side: the setting, the last guest reply, one guest operation at a time.
class Controller {
public:
    using Exec = std::function<int(const std::string& command, std::string& out, uint32_t timeout_ms)>;
    using Up = std::function<bool()>;                     // macOS is running and its exec channel is connected
    using Save = std::function<void(const std::string& settings_json)>;
    using Log = std::function<void(const std::string& line)>;

    Controller(Settings s, Exec exec, Up up, Save save, Log log)
        : s_(std::move(s)), exec_(std::move(exec)), up_(std::move(up)), save_(std::move(save)), log_(std::move(log)) {}

    Settings settings() const { std::lock_guard<std::mutex> g(mu_); return s_; }

    // GET: reads the guest live while macOS is up; while another guest operation runs, the last reply answers.
    std::string get() {
        const bool up = up_();
        if (up) {
            std::unique_lock<std::mutex> op(op_mu_, std::try_to_lock);
            if (op.owns_lock()) query();
        }
        return view(up);
    }

    // POST: 200 with the "transparency" object, or 400 with {"ok":false,"error":...}.
    int post(const std::string& body, std::string& json) {
        std::string mode;
        if (std::string e = parse_request(body, mode); !e.empty()) {
            json = "{\"ok\":false,\"error\":" + mj::quote(e) + "}";
            return 400;
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            s_.transparency = mode;
            changed_ = true;
            save_(settings_json(s_));
        }
        const bool up = up_();
        if (up) {
            std::lock_guard<std::mutex> op(op_mu_);   // after an apply at connect, if one runs
            // The user's explicit choice: set it even when the guest's file already says so (it may not be in place).
            std::string was;
            { std::lock_guard<std::mutex> g(mu_); was = known_setting_; }
            apply(mode, was.empty() ? "unknown" : was, "your choice");
        }
        json = view(up);
        return 200;
    }

    // Each connection, once the guest's payload is in place (off the streaming path: on its own thread).
    void on_guest_ready() {
        std::lock_guard<std::mutex> op(op_mu_);
        Settings s;
        {
            std::lock_guard<std::mutex> g(mu_);
            last_ = checking();
            s = s_;
        }
        if (!up_()) return;
        const Reply r = query();
        const std::string to = connect_action(s, r);
        if (!to.empty()) apply(to, r.status.setting, "the WSM setting");
    }

private:
    static Reply checking() { Reply r; r.problem = Problem::Checking; return r; }
    void record(const Reply& r) {   // mu_ held
        last_ = r;
        if (r.problem == Problem::None && r.have_status) {
            known_setting_ = r.status.setting;
            if (known_setting_ == s_.transparency) changed_ = false;
        }
    }
    Reply query() {   // op_mu_ held
        std::string out;
        const int rc = exec_(status_command(), out, kStatusTimeoutMs);
        Reply r = parse_status(rc, out);
        std::lock_guard<std::mutex> g(mu_);
        record(r);
        return r;
    }
    void apply(const std::string& mode, const std::string& was, const char* why) {   // op_mu_ held
        std::string out;
        const Reply set = parse_set(exec_(set_command(mode), out, kSetTimeoutMs), out);
        if (set.problem == Problem::None) {
            log_("macOS visual effects: set to " + mode + " (was " + was + ", " + why +
                 "); apps pick it up when they are reopened");
            if (set.have_status) {
                std::lock_guard<std::mutex> g(mu_);
                record(set);
            } else {
                query();
            }
            return;
        }
        log_("macOS visual effects: setting " + mode + " failed: " + problem_name(set.problem) +
             (set.detail.empty() ? "" : " (" + set.detail + ")"));
        std::lock_guard<std::mutex> g(mu_);
        last_.problem = set.problem;   // the guest state stays the one read before; the note says what failed
        last_.detail = set.detail;
    }
    std::string view(bool up) const {
        std::lock_guard<std::mutex> g(mu_);
        return view_json(s_, last_, up, known_setting_, changed_);
    }

    mutable std::mutex mu_;   // s_, last_, known_setting_, changed_ (never held over a guest call)
    std::mutex op_mu_;        // one guest operation at a time
    Settings s_;
    Reply last_ = checking();
    std::string known_setting_;   // the last setting the guest reported (kept while macOS is off)
    bool changed_ = false;        // a POST no guest read has confirmed yet
    Exec exec_;
    Up up_;
    Save save_;
    Log log_;
};

// ---- GET/POST /api/settings/macos: SIP and visual effects in one object ----

// The SIP object with "transparency":{...} added.
inline std::string combined_json(const std::string& sip_json, const std::string& glass_json) {
    const size_t end = sip_json.find_last_of('}');
    if (end == std::string::npos) return sip_json;
    return sip_json.substr(0, end) + ",\"transparency\":" + glass_json + "}";
}

// Which setting a POST body is for: "sip", "transparency" or "" (not exactly one of them).
inline std::string post_target(const std::string& body) {
    mj::Value v;
    if (!mj::parse(body, v) || !v.is_obj() || v.o.size() != 1) return "";
    const std::string& k = v.o[0].first;
    return k == "sip" || k == "transparency" ? k : "";
}

// wsmd's handler; the HTTP code, `json` the body. POST answers 200 with the whole GET object.
inline int handle_settings(const std::string& method, const std::string& body, sip::Controller& sipc, Controller& glassc,
                           std::string& json) {
    if (method != "POST") {
        const std::string s = sipc.get();
        json = combined_json(s, glassc.get());
        return 200;
    }
    const std::string target = post_target(body);
    std::string part;
    if (target == "sip") {
        const int code = sipc.post(body, part);
        json = code == 200 ? combined_json(part, glassc.get()) : part;
        return code;
    }
    if (target == "transparency") {
        const int code = glassc.post(body, part);
        if (code != 200) { json = part; return code; }
        json = combined_json(sipc.get(), part);
        return 200;
    }
    json = "{\"ok\":false,\"error\":" +
           mj::quote("the body is {\"sip\":\"on\"|\"off\"} or {\"transparency\":\"full\"|\"reduced\"}") + "}";
    return 400;
}

// ---- `wsm glass` ----
namespace cli {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;

inline const char* usage() { return "usage: wsm glass [status] [--json] | on | off\n"; }
inline const char* reopen_line() {
    return "macOS apps pick it up when they are reopened (or log out and in); simulator apps when relaunched.\n";
}

// 0 ok; 1 the guest could not be read or changed (the note says why); 2 usage; 4 wsmd not reachable or refused.
inline int glass_command(const std::vector<std::string>& args, const DaemonCall& call, std::ostream& out, std::ostream& err) {
    std::vector<std::string> a;
    bool json = false;
    for (const auto& s : args) {
        if (s == "--json") json = true;
        else a.push_back(s);
    }
    std::string sub = a.empty() ? "status" : a[0];
    if (sub == "full") sub = "on";
    if (sub == "reduced") sub = "off";
    if (a.size() > 1 || !(sub == "status" || sub == "on" || sub == "off")) {
        err << usage();
        return 2;
    }
    const bool set = sub != "status";
    const std::string mode = sub == "on" ? "full" : "reduced";
    std::string resp;
    const int code = call(set ? "POST" : "GET", "/api/settings/macos", set ? "{\"transparency\":\"" + mode + "\"}" : "", resp);
    mj::Value v;
    const bool parsed = mj::parse(resp, v) && v.is_obj();
    if (code != 200) {
        std::string msg = code <= 0 ? "wsmd is not running" : "wsmd answered " + std::to_string(code);
        if (parsed && !v.str("error").empty()) msg = v.str("error");
        err << "wsm glass: " << msg << "\n";
        return 4;
    }
    const mj::Value* t = parsed ? v.get("transparency") : nullptr;
    if (!t || !t->is_obj()) {
        err << "wsm glass: wsmd sent no visual effects setting (is wsmd older than wsm?)\n";
        return 4;
    }
    const std::string problem = t->str("problem");
    const int rc = problem.empty() || problem == "none" || problem == "not_running" || problem == "checking" ? 0 : 1;
    if (json) {
        out << detail::to_json(*t) << "\n";
        return rc;
    }
    const std::string setting = t->str("setting");
    out << "Visual effects (Liquid Glass and transparency): " << (setting == "reduced" ? "off (reduced transparency)" : "on (full)") << "\n";
    const mj::Value* g = t->get("guest");
    if (g && g->is_obj()) {
        const std::string mac = g->str("macos");
        out << "macOS: " << (mac == "full" ? "full (Liquid Glass)" : mac == "reduced" ? "reduced transparency" : "unknown") << "\n";
        const long sims = static_cast<long>(g->num("simulators", 0)), red = static_cast<long>(g->num("simulators_reduced", 0));
        out << "Simulator devices: " << sims << (sims ? ", " + std::to_string(red) + " with reduced transparency" : std::string()) << "\n";
    } else if (problem == "not_running") {
        out << "macOS: not running\n";
    }
    if (!t->str("note").empty()) out << t->str("note") << "\n";
    if (set && (problem.empty() || problem == "none")) out << reopen_line();
    return rc;
}

}  // namespace cli
}  // namespace wsm::runtime::glass
