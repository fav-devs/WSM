#pragma once
// macos_sip.hpp - System Integrity Protection (SIP) in WSM's macOS VM, set from Windows. Pure C++20 (the guest call,
// the settings file and the log are passed in), so tests/bus/wsm_sip_settings_tests.cpp runs it on Linux.
//
// The Mac side is `~/bin/wsmg sip status --json | on | off` (the guest payload, docs/guest-bundle.md): it edits
// csr-active-config in OpenCore's config.plist, which OpenCore writes at every boot, so a change applies at the next
// full stop and start of the VM. wsmd never restarts macOS for it.
//
// Settings: runtime\config\macos.json {"sip": "off"|"on", "sip_acknowledged": bool}, default off / false. The same
// file holds "transparency" (macos_glass.hpp): merge_settings skips it, glass::macos_file_json keeps it when saving.
// Informed choice: while sip_acknowledged is false wsmd never touches SIP in the guest (it does not even read it at
// connect). A POST /api/settings/macos (the Manager's dialog, `wsm sip on|off`) is the user's choice and sets it.
//
//   Controller::get        GET /api/settings/macos: the setting, the guest's state (read live while macOS runs)
//   Controller::post       POST {"sip":"on"|"off"}: stores it, applies it now if macOS runs, else at the next connect
//   Controller::on_guest_ready  at each connection (after the connect-time trim): applies a setting that differs
//   Controller::event_json the "sip" object in /api/vm/status, so /api/events tells the Manager a restart is due
//   cli::sip_command       `wsm sip status|on|off [--json]`
#include <cstdint>
#include <functional>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

#include "guest_tool.hpp"
#include "mini_json.hpp"

namespace wsm::runtime::sip {

struct Settings {
    std::string sip = "off";     // what the user wants: "off" | "on"
    bool acknowledged = false;   // the user chose (a POST): only then does wsmd change the guest
};

inline bool valid_mode(const std::string& m) { return m == "on" || m == "off"; }

inline std::string settings_json(const Settings& s) {
    return "{\"sip\":" + mj::quote(s.sip) + ",\"sip_acknowledged\":" + (s.acknowledged ? "true" : "false") + "}";
}

// macos.json back into `s`. "transparency" is macos_glass.hpp's and is skipped. Returns "" or what is wrong (then `s`
// is unchanged).
inline std::string merge_settings(Settings& s, const std::string& json) {
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return "expected a JSON object";
    Settings n = s;
    for (const auto& [k, val] : v.o) {
        if (k == "sip") {
            if (!val.is_str() || !valid_mode(val.s)) return "sip must be \"on\" or \"off\"";
            n.sip = val.s;
        } else if (k == "sip_acknowledged") {
            if (val.t != mj::Value::T::Bool) return "sip_acknowledged must be true or false";
            n.acknowledged = val.b;
        } else if (k != "transparency") {
            return "unknown key: " + k;
        }
    }
    s = n;
    return "";
}

// A POST body: exactly {"sip":"on"|"off"}. Acknowledgement is not the client's to send: the POST itself is the choice.
inline std::string parse_request(const std::string& body, std::string& mode) {
    mj::Value v;
    if (!mj::parse(body, v) || !v.is_obj()) return "expected a JSON object like {\"sip\":\"off\"}";
    if (v.o.size() != 1 || v.o[0].first != "sip") return "the body is {\"sip\":\"on\"} or {\"sip\":\"off\"}";
    const mj::Value& m = v.o[0].second;
    if (!m.is_str() || !valid_mode(m.s)) return "sip must be \"on\" or \"off\"";
    mode = m.s;
    return "";
}

// ---- The guest's side ----

// The commands for the guest exec channel. wsmg does its own `sudo -n`. kNoWsmg when the payload is not installed.
inline std::string guest_command(const std::string& args) {
    return "[ -x \"$HOME/bin/wsmg\" ] || exit " + std::to_string(guesttool::kNoWsmg) + "; \"$HOME/bin/wsmg\" sip " + args;
}
inline std::string status_command() { return guest_command("status --json"); }
inline std::string set_command(const std::string& mode) { return valid_mode(mode) ? guest_command(mode) : std::string(); }

inline constexpr uint32_t kStatusTimeoutMs = 30000;   // mounts the OpenCore partition: seconds, more under load
inline constexpr uint32_t kSetTimeoutMs = 60000;

// Why there is no guest state, or why a change did not happen. Names are the API's "problem" values.
enum class Problem { None, NotRunning, Checking, NoOpenCore, NoSudo, NoWsmg, OldPayload, Unreachable, EditFailed, Failed };
inline const char* problem_name(Problem p) {
    switch (p) {
        case Problem::None: return "";
        case Problem::NotRunning: return "not_running";
        case Problem::Checking: return "checking";
        case Problem::NoOpenCore: return "no_opencore";
        case Problem::NoSudo: return "no_sudo";
        case Problem::NoWsmg: return "no_wsmg";
        case Problem::OldPayload: return "payload_too_old";
        case Problem::Unreachable: return "unreachable";
        case Problem::EditFailed: return "edit_failed";
        case Problem::Failed: return "failed";
    }
    return "failed";
}

struct GuestStatus {
    bool opencore = false;
    std::string configured, configured_value;   // in OpenCore's config: on | off | custom, "0x00000067"
    std::string running, running_value;         // what this boot runs with: on | off | custom | unknown
    bool restart_needed = false;                // the two differ: a full stop and start applies the configured one
    std::string csrutil;                        // `csrutil status`, first line
    std::string error;                          // opencore false: why
};

struct Reply {
    Problem problem = Problem::Failed;
    bool have_status = false;   // `status` holds what the guest said (opencore may be false)
    GuestStatus status;
    std::string detail;         // the guest's error text, for the note
};

namespace detail {
// Guest text goes into JSON and the log: printable, one line, bounded.
inline std::string clean(const std::string& s, size_t limit = 200) {
    std::string o;
    for (unsigned char c : s) {
        if (o.size() >= limit) break;
        o.push_back(c < 0x20 || c == 0x7f ? ' ' : static_cast<char>(c));
    }
    while (!o.empty() && o.back() == ' ') o.pop_back();
    return o;
}
inline bool hex_value(const std::string& v) {
    if (v.empty()) return true;
    if (v.size() < 3 || v.size() > 18 || v[0] != '0' || (v[1] != 'x' && v[1] != 'X')) return false;
    for (size_t i = 2; i < v.size(); ++i) {
        const char c = v[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}
// The last line of the output that is a JSON object (ssh can add warnings before it).
inline bool last_object(const std::string& out, mj::Value& v) {
    size_t end = out.size();
    while (end > 0) {
        size_t start = out.rfind('\n', end - 1);
        start = start == std::string::npos ? 0 : start + 1;
        std::string line = out.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] == '{' && mj::parse(line, v) && v.is_obj()) return true;
        if (start == 0) break;
        end = start - 1;
    }
    return false;
}
inline std::string last_line(const std::string& out) {
    std::string s = out;
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    const size_t nl = s.rfind('\n');
    return clean(nl == std::string::npos ? s : s.substr(nl + 1));
}
// Exit codes both verbs share. None: not one of them.
inline Problem common_code(int rc) {
    if (rc == 3) return Problem::NoSudo;
    if (rc == 8) return Problem::NoOpenCore;
    if (rc == guesttool::kNoWsmg || rc == 127) return Problem::NoWsmg;   // 127: wsmg found its payload broken
    if (rc < 0 || rc == 255) return Problem::Unreachable;                // ssh failed or the timeout ended it
    return Problem::None;
}
}  // namespace detail

// `wsmg sip status --json`: its exit code and output (stdout and stderr) as the guest exec returned them.
inline Reply parse_status(int rc, const std::string& out) {
    Reply r;
    mj::Value v;
    const bool obj = detail::last_object(out, v);
    if (obj && v.get("opencore") && v.get("opencore")->t == mj::Value::T::Bool) {
        GuestStatus g;
        g.opencore = v.boolean("opencore", false);
        if (!g.opencore) {
            g.error = detail::clean(v.str("error"));
            r.have_status = true;
            r.status = g;
            r.problem = Problem::NoOpenCore;
            r.detail = g.error;
            return r;
        }
        g.configured = v.str("configured");
        g.running = v.str("running", "unknown");
        g.configured_value = v.str("configured_value");
        g.running_value = v.str("running_value");
        g.restart_needed = v.boolean("restart_needed", false);
        g.csrutil = detail::clean(v.str("csrutil"));
        const bool ok_conf = g.configured == "on" || g.configured == "off" || g.configured == "custom";
        const bool ok_run = g.running == "on" || g.running == "off" || g.running == "custom" || g.running == "unknown";
        if (rc == 0 && ok_conf && ok_run && detail::hex_value(g.configured_value) && detail::hex_value(g.running_value)) {
            r.problem = Problem::None;
            r.have_status = true;
            r.status = g;
            return r;
        }
        r.problem = Problem::Failed;
        r.detail = "unexpected answer from wsmg sip status";
        return r;
    }
    if (Problem p = detail::common_code(rc); p != Problem::None) {
        r.problem = p;
        r.detail = obj ? detail::clean(v.str("error")) : detail::last_line(out);
        return r;
    }
    // No JSON: a payload from before `wsmg sip status --json` (its usage error), or one without `sip` at all.
    r.problem = Problem::OldPayload;
    r.detail = detail::last_line(out);
    return r;
}

// `wsmg sip on|off`.
inline Reply parse_set(int rc, const std::string& out) {
    Reply r;
    if (rc == 0) { r.problem = Problem::None; return r; }
    r.detail = detail::last_line(out);
    if (rc == 9) r.problem = Problem::EditFailed;
    else if (Problem p = detail::common_code(rc); p != Problem::None) r.problem = p;
    else if (rc == 2) r.problem = Problem::OldPayload;   // the older wsm-sip.sh: "unknown argument off"
    else r.problem = Problem::Failed;
    return r;
}

// At connect: the mode to set in the guest, or "" for nothing. Never without the user's choice; never over a custom
// value someone set in macOS by hand (an explicit POST replaces it, a connect does not).
inline std::string connect_action(const Settings& s, const Reply& r) {
    if (!s.acknowledged || r.problem != Problem::None || !r.have_status || !r.status.opencore) return "";
    if (r.status.configured == "custom" || r.status.configured == s.sip) return "";
    return s.sip;
}

inline std::string guest_json(const GuestStatus& g) {
    if (!g.opencore) return "{\"opencore\":false,\"error\":" + mj::quote(g.error) + "}";
    return "{\"opencore\":true,\"configured\":" + mj::quote(g.configured) + ",\"configured_value\":" + mj::quote(g.configured_value) +
           ",\"running\":" + mj::quote(g.running) + ",\"running_value\":" + mj::quote(g.running_value) +
           ",\"restart_needed\":" + (g.restart_needed ? "true" : "false") + ",\"csrutil\":" + mj::quote(g.csrutil) + "}";
}

inline std::string problem_text(Problem p, const std::string& detail) {
    const std::string tail = detail.empty() ? std::string(".") : " (" + detail + ").";
    switch (p) {
        case Problem::None: case Problem::NotRunning: return "";
        case Problem::Checking: return "WSM is reading or changing SIP in macOS right now: ask again in a moment.";
        case Problem::NoOpenCore: return "WSM could not open OpenCore's settings in macOS" + tail;
        case Problem::NoSudo: return "WSM's passwordless sudo in macOS is missing: repair the macOS setup in WSM, then try again.";
        case Problem::NoWsmg:
        case Problem::OldPayload: return "The WSM tools in macOS are too old for the SIP setting: run a guest update.";
        case Problem::Unreachable: return "macOS did not answer.";
        case Problem::EditFailed: return "Changing OpenCore's settings failed; the file was put back" + tail;
        case Problem::Failed: return "Reading or changing SIP in macOS failed" + tail;
    }
    return "";
}

// What GET and POST answer, from the setting, the last guest reply and whether macOS is up now.
// known_configured: the last "configured" the guest reported (kept while macOS is off; "" = not since wsmd started).
inline std::string view_json(const Settings& s, const Reply& r, bool up, const std::string& known_configured) {
    const bool live = up && r.have_status;
    const bool restart = live && r.status.opencore && r.status.restart_needed;
    const bool pending = s.acknowledged && known_configured != s.sip && known_configured != "custom";
    const Problem problem = up ? r.problem : Problem::NotRunning;
    std::string note = problem_text(problem, r.detail);
    if (!note.empty() && problem != Problem::Checking && pending) note += " WSM tries again when macOS next starts.";
    if (note.empty()) {
        if (!up) {
            note = !s.acknowledged ? "WSM has not changed SIP in macOS: choose On or Off to let WSM manage it."
                   : pending ? "macOS is not running. When it next starts, WSM sets SIP " + s.sip +
                                   " if it differs; a full shut down and start of macOS then applies it."
                             : "macOS is not running.";
        } else if (restart) {
            note = "SIP " + r.status.configured + " is set for macOS's next start (this boot runs with SIP " + r.status.running +
                   "). Fully shut down and start macOS to apply.";
        } else if (!s.acknowledged) {
            note = "WSM has not changed SIP in macOS (it is " + r.status.configured + "): choose On or Off to let WSM manage it.";
        } else if (r.status.configured == "custom") {
            note = "macOS has a custom SIP value (" + r.status.configured_value + "): WSM leaves it alone until you choose On or Off again.";
        } else if (r.status.configured != s.sip) {
            note = "SIP is " + r.status.configured + " in macOS; WSM sets it to " + s.sip +
                   " when macOS next starts (choose again here to set it now).";
        } else {
            note = "SIP is " + r.status.configured + " in macOS.";
        }
    }
    return "{\"ok\":true,\"sip\":" + mj::quote(s.sip) + ",\"sip_acknowledged\":" + (s.acknowledged ? "true" : "false") +
           ",\"guest\":" + (live ? guest_json(r.status) : std::string("null")) + ",\"restart_needed\":" + (restart ? "true" : "false") +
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

    // GET: reads the guest live while macOS is up. While another guest operation runs (an apply at connect) it does
    // not wait for it: the last reply answers.
    std::string get() {
        const bool up = up_();
        if (up) {
            std::unique_lock<std::mutex> op(op_mu_, std::try_to_lock);
            if (op.owns_lock()) query();
        }
        return view(up);
    }

    // POST: 200 with the same shape as GET, or 400 with {"ok":false,"error":...}.
    int post(const std::string& body, std::string& json) {
        std::string mode;
        if (std::string e = parse_request(body, mode); !e.empty()) {
            json = "{\"ok\":false,\"error\":" + mj::quote(e) + "}";
            return 400;
        }
        {
            std::lock_guard<std::mutex> g(mu_);
            s_.sip = mode;
            s_.acknowledged = true;
            save_(settings_json(s_));
        }
        const bool up = up_();
        if (up) {
            std::lock_guard<std::mutex> op(op_mu_);   // after an apply at connect, if one runs
            const Reply r = query();
            // The user's explicit choice: it replaces a custom value too.
            if (r.problem == Problem::None && r.status.opencore && r.status.configured != mode) apply(mode, r.status.configured, "your choice");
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
            last_ = checking();   // a new boot: the last one's restart_needed is over
            s = s_;
        }
        if (!s.acknowledged || !up_()) return;   // the informed-choice rule: not even a read before the user chose
        const Reply r = query();
        const std::string to = connect_action(s, r);
        if (!to.empty()) apply(to, r.status.configured, "the WSM setting");
    }

    // {"restart_needed":b,"pending":b} for /api/vm/status (and so /api/events). No guest call.
    std::string event_json() const {
        const bool up = up_();
        std::lock_guard<std::mutex> g(mu_);
        const bool restart = up && last_.have_status && last_.status.opencore && last_.status.restart_needed;
        const bool pending = s_.acknowledged && known_configured_ != s_.sip && known_configured_ != "custom";
        return std::string("{\"restart_needed\":") + (restart ? "true" : "false") + ",\"pending\":" + (pending ? "true" : "false") + "}";
    }

private:
    static Reply checking() { Reply r; r.problem = Problem::Checking; return r; }
    Reply query() {   // op_mu_ held
        std::string out;
        const int rc = exec_(status_command(), out, kStatusTimeoutMs);
        Reply r = parse_status(rc, out);
        std::lock_guard<std::mutex> g(mu_);
        last_ = r;
        if (r.problem == Problem::None && r.status.opencore) known_configured_ = r.status.configured;
        return r;
    }
    void apply(const std::string& mode, const std::string& was, const char* why) {   // op_mu_ held
        std::string out;
        const Reply set = parse_set(exec_(set_command(mode), out, kSetTimeoutMs), out);
        if (set.problem == Problem::None) {
            log_("macOS SIP: set to " + mode + " in OpenCore (was " + was + ", " + why +
                 "); it applies at the next full shut down and start of macOS");
            query();
            return;
        }
        log_("macOS SIP: setting " + mode + " failed: " + problem_name(set.problem) + (set.detail.empty() ? "" : " (" + set.detail + ")"));
        std::lock_guard<std::mutex> g(mu_);
        last_.problem = set.problem;   // the guest state stays the one read before; the note says what failed
        last_.detail = set.detail;
    }
    std::string view(bool up) const {
        std::lock_guard<std::mutex> g(mu_);
        return view_json(s_, last_, up, known_configured_);
    }

    mutable std::mutex mu_;   // s_, last_, known_configured_ (never held over a guest call)
    std::mutex op_mu_;        // one guest operation at a time
    Settings s_;
    Reply last_ = checking();
    std::string known_configured_;
    Exec exec_;
    Up up_;
    Save save_;
    Log log_;
};

// ---- `wsm sip` ----
namespace cli {

using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;

inline const char* usage() { return "usage: wsm sip [status] [--json] | on | off\n"; }
inline const char* restart_line() { return "Fully shut down and start macOS to apply (wsm stop, then wsm start).\n"; }

// 0 ok; 1 the guest could not be read or changed (the note says why); 2 usage; 4 wsmd not reachable or refused.
inline int sip_command(const std::vector<std::string>& args, const DaemonCall& call, std::ostream& out, std::ostream& err) {
    std::vector<std::string> a;
    bool json = false;
    for (const auto& s : args) {
        if (s == "--json") json = true;
        else a.push_back(s);
    }
    const std::string sub = a.empty() ? "status" : a[0];
    if (a.size() > 1 || !(sub == "status" || valid_mode(sub))) {
        err << usage();
        return 2;
    }
    const bool set = sub != "status";
    std::string resp;
    const int code = call(set ? "POST" : "GET", "/api/settings/macos", set ? "{\"sip\":\"" + sub + "\"}" : "", resp);
    mj::Value v;
    const bool parsed = mj::parse(resp, v) && v.is_obj();
    if (code != 200) {
        std::string msg = code <= 0 ? "wsmd is not running" : "wsmd answered " + std::to_string(code);
        if (parsed && !v.str("error").empty()) msg = v.str("error");
        err << "wsm sip: " << msg << "\n";
        return 4;
    }
    if (!parsed) {
        err << "wsm sip: wsmd sent something that is not JSON\n";
        return 4;
    }
    const std::string problem = v.str("problem");
    const int rc = problem.empty() || problem == "not_running" || problem == "checking" ? 0 : 1;
    if (json) {
        out << resp << "\n";
        return rc;
    }
    const bool ack = v.boolean("sip_acknowledged", false);
    out << "SIP setting: " << v.str("sip") << (ack ? "" : "   (not chosen yet: WSM changes nothing in macOS until you run wsm sip on|off)") << "\n";
    const mj::Value* g = v.get("guest");
    if (g && g->is_obj() && g->boolean("opencore", false)) {
        out << "macOS: configured " << g->str("configured") << " (" << g->str("configured_value") << "), running "
            << g->str("running") << (g->str("running_value").empty() ? "" : " (" + g->str("running_value") + ")")
            << ", restart needed: " << (g->boolean("restart_needed", false) ? "yes" : "no") << "\n";
    } else if (problem == "not_running") {
        out << "macOS: not running\n";
    }
    const bool restart = v.boolean("restart_needed", false);
    if (!v.str("note").empty() && (!restart || !problem.empty())) out << v.str("note") << "\n";
    if (restart) out << restart_line();
    return rc;
}

}  // namespace cli
}  // namespace wsm::runtime::sip
