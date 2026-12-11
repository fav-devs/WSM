#pragma once
// Wsmfile desired-vs-actual: reads what WSM has now from the daemon's own GET endpoints, compares it with wsm.toml
// and makes a plan of calls to the daemon's existing POST endpoints (one per changed setting). Nothing here talks to
// the network or the OS; the endpoint mapping is documented in docs/wsmfile.md and must stay in step with it.
// Pure code, unit tested on Linux (tests/wsm_wsmfile_tests.cpp).
#include "wsm/mini_json.hpp"
#include "wsm/sha256.hpp"
#include "wsm/wsmfile/model.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace wsm::wsmfile {

namespace mj = wsm::runtime::mj;

// ---------------------------------------------------------------- what WSM has now

struct InstalledApp { std::string id, name, version, source, policy, pin; };

struct Live {
    Config c;                               // every value WSM reported
    std::vector<InstalledApp> apps;
    bool apps_known = false;
    std::vector<std::pair<std::string, std::string>> adapters;   // (id, name) for bridged mode
    bool mac_running = false;
    // Guest ops (see guest_ops()): which are not yet in place, from POST /api/guest/config {"mode":"check"}.
    bool guest_checked = false;
    std::vector<bool> guest_needed;
    std::vector<std::string> guest_messages;
    std::string guest_error;
    std::vector<std::string> unreadable;    // "GET /api/..." that did not answer 200 (an older WSM, or the Mac is off)
    bool readable(const std::string& what) const { for (auto& u : unreadable) if (u == what) return false; return true; }
};

// One HTTP answer, kept by "METHOD /path".
using Reads = std::map<std::string, std::pair<int, std::string>>;

// ---------------------------------------------------------------- guest operations (wsm-guest-config.sh line protocol)

namespace detail {
inline std::string b64(const std::string& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
        o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += t[v & 63];
    }
    if (i + 1 == in.size()) { const uint32_t v = uint8_t(in[i]) << 16; o += t[v >> 18]; o += t[(v >> 12) & 63]; o += "=="; }
    else if (i + 2 == in.size()) { const uint32_t v = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8); o += t[v >> 18]; o += t[(v >> 12) & 63]; o += t[(v >> 6) & 63]; o += '='; }
    return o;
}
}  // namespace detail

// One line per thing [guest] asks for, in the order they must run. Fields are separated by one space; free text is
// base64 so it can't break the line or reach a shell unquoted. Read by src/wsm-guest/agent/wsm-guest-config.sh.
//   CLT                                              Command Line Tools installed
//   HOMEBREW                                         Homebrew installed
//   FORMULA <name>                                   brew formula installed
//   DEFAULTS <b64 domain> <b64 key> <type> <b64 value> <0|1 current host>
//   AGENT <label> <0|1 run at load> <0|1 keep alive> <b64 program, arguments joined by newlines>
//   SCRIPT <name> <once|always> <sha256 of the text> <b64 text>
struct GuestOp { std::string line, summary; };
inline std::vector<GuestOp> guest_ops(const Guest& g) {
    std::vector<GuestOp> o;
    if (g.command_line_tools && *g.command_line_tools) o.push_back({"CLT", "install the Command Line Tools"});
    const bool brew_needed = (g.homebrew && *g.homebrew) || (g.brew && !g.brew->empty());
    if (brew_needed) o.push_back({"HOMEBREW", "install Homebrew"});
    if (g.brew) for (auto& f : *g.brew) o.push_back({"FORMULA " + f, "brew install " + f});
    for (auto& d : g.defaults)
        o.push_back({"DEFAULTS " + detail::b64(d.domain) + " " + detail::b64(d.key) + " " + d.type + " " + detail::b64(d.value) + (d.current_host ? " 1" : " 0"),
                     "defaults write " + d.domain + " " + d.key + " -" + d.type + " " + d.value});
    for (auto& a : g.launch_agents) {
        std::string prog;
        for (size_t i = 0; i < a.program.size(); ++i) prog += (i ? "\n" : "") + a.program[i];
        o.push_back({"AGENT " + a.label + (a.run_at_load ? " 1" : " 0") + (a.keep_alive ? " 1" : " 0") + " " + detail::b64(prog), "launch agent " + a.label});
    }
    for (auto& s : g.scripts)
        o.push_back({"SCRIPT " + s.name + " " + s.run + " " + wsm::sha256::hex(s.body) + " " + detail::b64(s.body),
                     "script " + s.name + (s.run == "once" ? " (once)" : " (every apply)")});
    return o;
}

// ---------------------------------------------------------------- reading the live state

namespace detail {

inline bool ok_json(const Reads& r, const std::string& what, mj::Value& v) {
    auto it = r.find(what);
    return it != r.end() && it->second.first == 200 && mj::parse(it->second.second, v) && v.is_obj();
}
inline int num(const mj::Value& v, const char* k, int def) { return static_cast<int>(v.num(k, def)); }

}  // namespace detail

// The GET requests read_live() understands, in a stable order.
inline std::vector<std::string> live_reads() {
    return {"GET /api/vm/status", "GET /api/settings/resources", "GET /api/settings/gpu", "GET /api/settings/auto-start",
            "GET /api/settings/idle-shutdown", "GET /api/settings/audio-input", "GET /api/settings/ui-scale", "GET /api/settings/second-display",
            "GET /api/settings/host-usage", "GET /api/settings/resource-profiles", "GET /api/library", "GET /api/settings/links",
            "GET /api/settings/notifications", "GET /api/settings/hotkeys", "GET /api/share", "GET /api/files/status", "GET /api/net/status",
            "GET /api/settings/integration", "GET /api/settings/iconic-thumbnails", "GET /api/settings/native-resample", "GET /api/session",
            "GET /api/snapshots", "GET /api/settings/devices", "GET /api/settings/memory", "GET /api/settings/canvas-display"};
}

inline Live read_live(const Reads& r) {
    using detail::ok_json;
    Live L;
    for (auto& w : live_reads()) { mj::Value v; if (!ok_json(r, w, v)) L.unreadable.push_back(w); }
    mj::Value v;
    if (ok_json(r, "GET /api/vm/status", v)) L.mac_running = v.str("state") == "ready" || v.str("state") == "paused";
    if (ok_json(r, "GET /api/settings/resources", v)) { L.c.vm.cpus = detail::num(v, "cpus", 4); L.c.vm.memory_mib = detail::num(v, "memory_mib", 5120); }
    if (ok_json(r, "GET /api/settings/gpu", v)) { const std::string s = v.str("selected"); L.c.vm.gpu = s.empty() ? "auto" : detail::lower(s); }
    if (ok_json(r, "GET /api/settings/auto-start", v)) L.c.vm.auto_start = v.boolean("enabled", false);
    if (ok_json(r, "GET /api/settings/idle-shutdown", v)) L.c.vm.idle_shutdown = v.boolean("enabled", false);
    if (ok_json(r, "GET /api/settings/audio-input", v)) L.c.vm.audio_input = v.boolean("enabled", false);
    if (ok_json(r, "GET /api/settings/ui-scale", v)) L.c.vm.ui_scale = v.str("setting", "auto");
    if (ok_json(r, "GET /api/settings/second-display", v)) {
        const mj::Value* s = v.get("settings");
        if (s && s->is_obj()) {
            auto& e = L.c.vm.extra;
            e.mode = s->str("mode", "off"); e.count = detail::num(*s, "count", 1); e.main_monitor = detail::num(*s, "main_monitor", -1);
            if (const mj::Value* d = s->get("displays"); d && d->is_arr())
                for (size_t i = 0; i < 2 && i < d->a.size(); ++i) {
                    const int w = detail::num(d->a[i], "width", 0), h = detail::num(d->a[i], "height", 0);
                    e.monitor[i] = detail::num(d->a[i], "monitor", -1);
                    e.size[i] = w > 0 && h > 0 ? std::to_string(w) + "x" + std::to_string(h) : std::string("auto");
                }
        }
    }
    if (ok_json(r, "GET /api/settings/canvas-display", v)) {
        const mj::Value* s = v.get("settings");
        if (s && s->is_obj()) { L.c.windows.canvas = s->str("mode", "off"); L.c.windows.canvas_source = s->str("source", "auto"); }
    }
    if (ok_json(r, "GET /api/settings/host-usage", v)) L.c.resources.host_usage = v.str("mode", "balanced");
    if (ok_json(r, "GET /api/settings/resource-profiles", v)) {
        L.c.resources.profiles_enabled = v.boolean("enabled", false);
        if (const mj::Value* p = v.get("profiles"); p && p->is_obj()) {
            if (const mj::Value* l = p->get("lean"); l && l->is_obj()) L.c.resources.lean = Size{detail::num(*l, "cpus", 0), detail::num(*l, "memory_mib", 0)};
            if (const mj::Value* d = p->get("desktop"); d && d->is_obj()) L.c.resources.desktop = Size{detail::num(*d, "cpus", 0), detail::num(*d, "memory_mib", 0)};
        }
    }
    if (ok_json(r, "GET /api/library", v)) {
        if (const mj::Value* s = v.get("settings"); s && s->is_obj()) {
            L.c.apps.update_policy = s->str("update_policy", "ask");
            L.c.apps.update_check = s->str("update_check", "daily");
            L.c.apps.update_time = s->str("update_time", "");
            L.c.apps.start_vm_for_updates = s->boolean("start_vm", false);
        }
        if (const mj::Value* a = v.get("apps"); a && a->is_arr()) {
            L.apps_known = true;
            for (auto& x : a->a) if (x.is_obj()) L.apps.push_back({x.str("id"), x.str("name"), x.str("version"), x.str("source"), x.str("policy"), x.str("pin")});
        }
    }
    if (ok_json(r, "GET /api/settings/links", v)) {
        L.c.links.mac_to_windows = v.boolean("mac_to_windows", false);
        L.c.links.default_target = v.str("default", "windows");
        std::vector<std::string> ask; std::vector<LinkRule> rules;
        if (const mj::Value* a = v.get("ask_first"); a && a->is_arr()) for (auto& x : a->a) if (x.is_str()) ask.push_back(x.s);
        if (const mj::Value* a = v.get("rules"); a && a->is_arr()) for (auto& x : a->a) if (x.is_obj()) rules.push_back({x.str("match"), x.str("target")});
        L.c.links.ask_first = ask; L.c.links.rules = rules;
    }
    if (ok_json(r, "GET /api/settings/notifications", v)) {
        auto& n = L.c.notifications;
        n.enabled = v.boolean("enabled", false); n.respect_focus_assist = v.boolean("respect_focus_assist", true); n.show_body = v.boolean("show_body", true);
        n.rate_per_minute = detail::num(v, "rate_per_minute", 20); n.rate_per_app_per_minute = detail::num(v, "rate_per_app_per_minute", 6);
        std::vector<NotifyApp> apps;
        if (const mj::Value* a = v.get("apps"); a && a->is_arr()) for (auto& x : a->a) if (x.is_obj()) apps.push_back({x.str("bundle"), x.str("mode", "mute")});
        n.apps = apps;
    }
    if (ok_json(r, "GET /api/settings/hotkeys", v)) {
        if (const mj::Value* a = v.get("hotkeys"); a && a->is_arr())
            for (auto& x : a->a) if (x.is_obj() && !x.str("action").empty()) L.c.hotkeys.chords.push_back({x.str("action"), x.str("chord")});
    }
    if (ok_json(r, "GET /api/share", v)) L.c.files.windows_drives = v.boolean("enabled", true);
    if (ok_json(r, "GET /api/files/status", v)) L.c.files.mac_files = v.boolean("running", false);
    if (ok_json(r, "GET /api/net/status", v)) {
        L.c.network.mode = v.str("mode", "nat");
        L.c.network.adapter = v.str("adapter");
        std::vector<Forward> fw;
        if (const mj::Value* a = v.get("forwards"); a && a->is_arr())
            for (auto& x : a->a) if (x.is_obj()) {
                Forward f; f.proto = x.str("proto", "tcp"); f.bind = x.str("bind", "127.0.0.1"); f.host = detail::num(x, "host", 0);
                f.guest = detail::num(x, "guest", 0); f.label = x.str("label"); fw.push_back(f);
            }
        L.c.network.forwards = fw;
        if (const mj::Value* a = v.get("adapters"); a && a->is_arr())
            for (auto& x : a->a) if (x.is_obj()) L.adapters.push_back({x.str("id"), x.str("name")});
    }
    if (ok_json(r, "GET /api/settings/integration", v)) {
        auto& i = L.c.integration;
        i.start_menu_folder = v.str("start_menu_folder", "Mac Apps");
        i.desktop_shortcuts = v.boolean("desktop_shortcuts", true);
        i.context_menu = v.boolean("context_menu", true);
        std::vector<std::string> ow;
        if (const mj::Value* a = v.get("open_with"); a && a->is_arr()) for (auto& x : a->a) if (x.is_str()) ow.push_back(x.s);
        i.open_with = ow;
    }
    if (ok_json(r, "GET /api/settings/iconic-thumbnails", v)) L.c.shell.iconic_thumbnails = v.boolean("enabled", false);
    if (ok_json(r, "GET /api/settings/native-resample", v)) L.c.shell.sharper_scaling = v.boolean("enabled", false);
    if (ok_json(r, "GET /api/session", v)) L.c.shell.full_session_shortcut = v.boolean("shortcut", false);
    if (ok_json(r, "GET /api/snapshots", v)) {
        if (const mj::Value* s = v.get("settings"); s && s->is_obj()) {
            auto& n = L.c.snapshots;
            n.keep_auto_points = detail::num(*s, "max_auto", 3); n.reserve_gb = detail::num(*s, "reserve_gb", 0);
            n.before_wsm_update = s->boolean("auto_update", true); n.before_repair = s->boolean("auto_repair", true);
            n.safety_before_restore = s->boolean("safety_before_restore", true);
        }
    }
    if (ok_json(r, "GET /api/settings/memory", v)) {
        auto& n = L.c.memory;
        n.adaptive = v.boolean("adaptive", true);
        n.limit_mib = detail::num(v, "limit_mib", 0);
        n.release = v.str("release", "auto");
    }
    if (ok_json(r, "GET /api/settings/devices", v)) {
        auto& n = L.c.devices;
        n.bus = v.boolean("bus", false); n.wifi_status = v.boolean("wifi_status", false);
        const mj::Value* a = v.get("audio");
        n.audio_enabled = a && a->is_obj() && a->boolean("enabled", false);
        n.audio_output = a && a->is_obj() ? a->str("output", "default") : "default";
        n.audio_input = a && a->is_obj() ? a->str("input", "default") : "default";
        const mj::Value* cam = v.get("camera");
        n.camera_mode = cam && cam->is_obj() ? cam->str("mode", "off") : "off";
        n.camera_device = cam && cam->is_obj() ? cam->str("device", "default") : "default";
        n.camera_transfer = cam && cam->is_obj() ? cam->str("transfer", "iso") : "iso";
        const mj::Value* in = v.get("input");
        n.input_enabled = in && in->is_obj() && in->boolean("enabled", false);
        std::vector<InputRuleEntry> rules;
        if (const mj::Value* ra = in && in->is_obj() ? in->get("rules") : nullptr; ra && ra->is_arr())
            for (auto& x : ra->a) if (x.is_obj()) rules.push_back({x.str("match"), x.str("forward")});
        n.input_rules = rules;
        std::vector<UsbRemember> rem;
        if (const mj::Value* ua = v.get("usb_remember"); ua && ua->is_arr())
            for (auto& x : ua->a) if (x.is_obj() && x.str("choice") != "ask") rem.push_back({x.str("device"), x.str("choice")});
        n.usb_remember = rem;
    }
    return L;
}

// Adds the answer of POST /api/guest/config {"mode":"check"}: {ok, results:[{state:"ok"|"need"|"fail", message}]}.
inline void read_guest_check(Live& L, int code, const std::string& body, size_t op_count) {
    L.guest_checked = false;
    mj::Value v;
    if (code == 0) { L.guest_error = "WSM did not answer"; return; }
    if (!mj::parse(body, v) || !v.is_obj()) { L.guest_error = "the guest check gave no answer"; return; }
    if (code != 200 || !v.boolean("ok", false)) { L.guest_error = v.str("error", "the guest check failed"); return; }
    const mj::Value* a = v.get("results");
    if (!a || !a->is_arr() || a->a.size() != op_count) { L.guest_error = "the guest check answered for a different list"; return; }
    L.guest_checked = true;
    for (auto& x : a->a) {
        const std::string st = x.is_obj() ? x.str("state") : "";
        L.guest_needed.push_back(st != "ok");
        L.guest_messages.push_back(x.is_obj() ? x.str("message") : "");
    }
}

// ---------------------------------------------------------------- the plan

struct Call { std::string method, path, body; bool empty() const { return method.empty(); } };

struct Step {
    std::string key;           // what it changes: "vm.cpus", "network.forward[8080/tcp]"
    std::string summary;       // "vm.cpus: 4 -> 6"
    Call call;                 // the endpoint that sets it
    Call undo;                 // the call that puts back the value read before (empty: cannot be undone)
    bool restart_needed = false;   // takes effect at the next start of macOS
    bool needs_mac = false;        // only possible while macOS is running
    bool deferred = false;         // needs_mac and the Mac is off: skipped, applied by a later `apply`
    std::string poll;              // async job: GET this until {"done":true} ("" = synchronous)
};

struct Plan {
    std::vector<Step> steps;
    std::vector<std::string> notes;    // things the user should know (read failures, irreversible steps)
    bool empty() const { for (auto& s : steps) if (!s.deferred) return false; return true; }
    bool restart_needed() const { for (auto& s : steps) if (s.restart_needed && !s.deferred) return true; return false; }
};

namespace detail {

inline std::string onoff(bool b) { return b ? "on" : "off"; }
inline std::string yesno(bool b) { return b ? "true" : "false"; }
inline std::string show(const Opt<bool>& b) { return b ? (*b ? "true" : "false") : "?"; }
inline std::string show(const Opt<int>& i) { return i ? std::to_string(*i) : "?"; }
inline std::string show(const Opt<std::string>& s) { return s ? "\"" + *s + "\"" : "?"; }

template <class T> bool differs(const Opt<T>& want, const Opt<T>& have) { return want && (!have || *want != *have); }

inline std::string rules_json(const std::vector<LinkRule>& rules) {
    std::string o = "[";
    for (size_t i = 0; i < rules.size(); ++i) o += std::string(i ? "," : "") + "{\"match\":" + mj::quote(rules[i].match) + ",\"target\":" + mj::quote(rules[i].target) + "}";
    return o + "]";
}
inline std::string strings_json(const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += std::string(i ? "," : "") + mj::quote(v[i]);
    return o + "]";
}
inline std::string apps_json(const std::vector<NotifyApp>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += std::string(i ? "," : "") + "{\"bundle\":" + mj::quote(v[i].bundle) + ",\"mode\":" + mj::quote(v[i].mode) + "}";
    return o + "]";
}
inline std::string size_json(const Size& s) { return "{\"cpus\":" + std::to_string(s.cpus) + ",\"memory_mib\":" + std::to_string(s.memory_mib) + "}"; }
inline std::string forward_json(const Forward& f) {
    return "{\"host\":" + std::to_string(f.host) + ",\"guest\":" + std::to_string(f.guest) + ",\"proto\":" + mj::quote(f.proto) +
           ",\"bind\":" + mj::quote(f.bind) + ",\"label\":" + mj::quote(f.label) + "}";
}
inline std::string forward_name(const Forward& f) { return std::to_string(f.host) + "/" + f.proto; }
inline std::string input_rules_json(const std::vector<InputRuleEntry>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += std::string(i ? "," : "") + "{\"match\":" + mj::quote(v[i].match) + ",\"forward\":" + mj::quote(v[i].forward) + "}";
    return o + "]";
}
// devices.usb.remember compared as a set; "ask" entries mean "not remembered" (wsmd does not list them).
inline std::vector<UsbRemember> remembered(const std::vector<UsbRemember>& v) {
    std::vector<UsbRemember> o;
    for (auto& e : v) if (e.choice != "ask") o.push_back(e);
    std::sort(o.begin(), o.end(), [](const UsbRemember& a, const UsbRemember& b) { return a.device < b.device; });
    return o;
}
inline std::string remember_json(const std::vector<UsbRemember>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += std::string(i ? "," : "") + "{\"device\":" + mj::quote(v[i].device) + ",\"choice\":" + mj::quote(v[i].choice) + "}";
    return o + "]";
}

// A boolean setting with an "on"/"off" body.
inline void onoff_step(Plan& p, const std::string& key, const Opt<bool>& want, const Opt<bool>& have, const std::string& path, bool restart = false) {
    if (!differs(want, have)) return;
    Step s; s.key = key; s.summary = key + ": " + show(have) + " -> " + show(want);
    s.call = {"POST", path, onoff(*want)};
    if (have) s.undo = {"POST", path, onoff(*have)};
    s.restart_needed = restart;
    p.steps.push_back(std::move(s));
}

// Partial JSON object: only the fields that differ (wsmd's settings endpoints merge them into what they have).
struct Patch {
    std::string fwd, back; std::vector<std::string> changed;
    void add(const std::string& name, const std::string& want_json, const std::string& have_json, const std::string& label) {
        fwd += (fwd.empty() ? "" : ",") + ("\"" + name + "\":" + want_json);
        back += (back.empty() ? "" : ",") + ("\"" + name + "\":" + have_json);
        changed.push_back(label);
    }
    bool any() const { return !changed.empty(); }
};

}  // namespace detail

// Compares `want` with `live` and returns the calls that make WSM match. Only keys written in wsm.toml are touched.
inline Plan diff(const Config& want, const Live& live) {
    using namespace detail;
    Plan p;
    const Config& have = live.c;
    auto unread = [&](const char* what, const char* section) {
        if (!live.readable(what)) p.notes.push_back(std::string(section) + ": WSM did not report its current value (" + what + "); it is set anyway");
    };

    // [resources.profiles] first: turning profiles off must come before vm.cpus / vm.memory_mib (wsmd refuses those while on).
    {
        Patch pt;
        if (differs(want.resources.profiles_enabled, have.resources.profiles_enabled))
            pt.add("enabled", yesno(*want.resources.profiles_enabled), yesno(have.resources.profiles_enabled.value_or(false)), "resources.profiles.enabled: " + show(have.resources.profiles_enabled) + " -> " + show(want.resources.profiles_enabled));
        if (want.resources.lean && (!have.resources.lean || *want.resources.lean != *have.resources.lean))
            pt.add("lean", size_json(*want.resources.lean), size_json(have.resources.lean.value_or(Size{3, 6144})), "resources.profiles.lean");
        if (want.resources.desktop && (!have.resources.desktop || *want.resources.desktop != *have.resources.desktop))
            pt.add("desktop", size_json(*want.resources.desktop), size_json(have.resources.desktop.value_or(Size{5, 10240})), "resources.profiles.desktop");
        if (pt.any()) {
            unread("GET /api/settings/resource-profiles", "resources.profiles");
            Step s; s.key = "resources.profiles";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "" : "; ") + c;
            s.call = {"POST", "/api/settings/resource-profiles", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/resource-profiles")) s.undo = {"POST", "/api/settings/resource-profiles", "{" + pt.back + "}"};
            s.restart_needed = true;
            p.steps.push_back(std::move(s));
        }
    }

    // [vm]
    if (want.vm.cpus && want.vm.memory_mib && (differs(want.vm.cpus, have.vm.cpus) || differs(want.vm.memory_mib, have.vm.memory_mib))) {
        unread("GET /api/settings/resources", "vm.cpus");
        Step s; s.key = "vm.cpus";
        s.summary = "vm.cpus / vm.memory_mib: " + show(have.vm.cpus) + " CPUs, " + show(have.vm.memory_mib) + " MiB -> " + show(want.vm.cpus) + " CPUs, " + show(want.vm.memory_mib) + " MiB";
        s.call = {"POST", "/api/settings/resources", std::to_string(*want.vm.cpus) + " " + std::to_string(*want.vm.memory_mib)};
        if (have.vm.cpus && have.vm.memory_mib) s.undo = {"POST", "/api/settings/resources", std::to_string(*have.vm.cpus) + " " + std::to_string(*have.vm.memory_mib)};
        s.restart_needed = true;
        p.steps.push_back(std::move(s));
    }
    if (differs(want.vm.gpu, have.vm.gpu)) {
        Step s; s.key = "vm.gpu"; s.summary = "vm.gpu: " + show(have.vm.gpu) + " -> " + show(want.vm.gpu);
        s.call = {"POST", "/api/settings/gpu", *want.vm.gpu};
        if (have.vm.gpu) s.undo = {"POST", "/api/settings/gpu", *have.vm.gpu};
        s.restart_needed = true;
        p.steps.push_back(std::move(s));
    }
    onoff_step(p, "vm.auto_start", want.vm.auto_start, have.vm.auto_start, "/api/settings/auto-start");
    onoff_step(p, "vm.idle_shutdown", want.vm.idle_shutdown, have.vm.idle_shutdown, "/api/settings/idle-shutdown");
    onoff_step(p, "vm.audio_input", want.vm.audio_input, have.vm.audio_input, "/api/settings/audio-input", true);
    if (differs(want.vm.ui_scale, have.vm.ui_scale)) {
        Step s; s.key = "vm.display.ui_scale"; s.summary = "vm.display.ui_scale: " + show(have.vm.ui_scale) + " -> " + show(want.vm.ui_scale);
        s.call = {"POST", "/api/settings/ui-scale", *want.vm.ui_scale};
        if (have.vm.ui_scale) s.undo = {"POST", "/api/settings/ui-scale", *have.vm.ui_scale};
        p.steps.push_back(std::move(s));
    }
    {
        // [vm.display.extra]: real extra Mac displays (docs/multi-display.md); the VNC servers and sizes need macOS started again.
        const auto& w = want.vm.extra; const auto& h = have.vm.extra;
        Patch pt;
        if (differs(w.mode, h.mode)) pt.add("mode", mj::quote(*w.mode), mj::quote(h.mode.value_or("off")), "mode " + show(h.mode) + " -> " + show(w.mode));
        if (differs(w.count, h.count)) pt.add("count", std::to_string(*w.count), std::to_string(h.count.value_or(1)), "count " + show(h.count) + " -> " + show(w.count));
        if (differs(w.main_monitor, h.main_monitor))
            pt.add("main_monitor", std::to_string(*w.main_monitor), std::to_string(h.main_monitor.value_or(-1)), "main_monitor " + show(h.main_monitor) + " -> " + show(w.main_monitor));
        bool disp_differs = false;
        for (int k = 0; k < 2; ++k) disp_differs |= differs(w.monitor[k], h.monitor[k]) || differs(w.size[k], h.size[k]);
        if (disp_differs) {
            auto entry = [](const Opt<int>& mon, const Opt<std::string>& size) {
                int wd = 0, ht = 0;
                if (size && *size != "auto") std::sscanf(size->c_str(), "%dx%d", &wd, &ht);
                return "{\"monitor\":" + std::to_string(mon.value_or(-1)) + ",\"width\":" + std::to_string(wd) + ",\"height\":" + std::to_string(ht) + "}";
            };
            std::string f, bk;
            for (int k = 0; k < 2; ++k) {
                f += (k ? "," : "") + entry(w.monitor[k] ? w.monitor[k] : h.monitor[k], w.size[k] ? w.size[k] : h.size[k]);
                bk += (k ? "," : "") + entry(h.monitor[k], h.size[k]);
            }
            pt.add("displays", "[" + f + "]", "[" + bk + "]", "displays");
        }
        if (pt.any()) {
            Step s; s.key = "vm.display.extra";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "vm.display.extra: " : ", ") + c;
            s.call = {"POST", "/api/settings/second-display", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/second-display")) s.undo = {"POST", "/api/settings/second-display", "{" + pt.back + "}"};
            s.restart_needed = true;
            p.steps.push_back(std::move(s));
        }
    }

    // [resources]
    if (differs(want.resources.host_usage, have.resources.host_usage)) {
        Step s; s.key = "resources.host_usage"; s.summary = "resources.host_usage: " + show(have.resources.host_usage) + " -> " + show(want.resources.host_usage);
        s.call = {"POST", "/api/settings/host-usage", *want.resources.host_usage};
        if (have.resources.host_usage) s.undo = {"POST", "/api/settings/host-usage", *have.resources.host_usage};
        p.steps.push_back(std::move(s));
    }

    // [links]: one POST with the changed fields (rules and ask_first are replaced whole).
    {
        const auto& w = want.links; const auto& h = have.links;
        Patch pt;
        if (differs(w.mac_to_windows, h.mac_to_windows)) pt.add("mac_to_windows", yesno(*w.mac_to_windows), yesno(h.mac_to_windows.value_or(false)), "mac_to_windows " + show(h.mac_to_windows) + " -> " + show(w.mac_to_windows));
        if (differs(w.default_target, h.default_target)) pt.add("default", mj::quote(*w.default_target), mj::quote(h.default_target.value_or("windows")), "default " + show(h.default_target) + " -> " + show(w.default_target));
        if (differs(w.ask_first, h.ask_first)) pt.add("ask_first", strings_json(*w.ask_first), strings_json(h.ask_first.value_or(std::vector<std::string>{})), "ask_first (" + std::to_string(w.ask_first->size()) + " sites)");
        if (differs(w.rules, h.rules)) pt.add("rules", rules_json(*w.rules), rules_json(h.rules.value_or(std::vector<LinkRule>{})), "rules (" + std::to_string(h.rules ? h.rules->size() : 0) + " -> " + std::to_string(w.rules->size()) + ")");
        if (pt.any()) {
            unread("GET /api/settings/links", "links");
            Step s; s.key = "links";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "links: " : ", ") + c;
            s.call = {"POST", "/api/settings/links", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/links")) s.undo = {"POST", "/api/settings/links", "{" + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
    }

    // [notifications]
    {
        const auto& w = want.notifications; const auto& h = have.notifications;
        Patch pt;
        auto b = [&](const char* k, const Opt<bool>& wv, const Opt<bool>& hv, bool def) {
            if (differs(wv, hv)) pt.add(k, yesno(*wv), yesno(hv.value_or(def)), std::string(k) + " " + show(hv) + " -> " + show(wv));
        };
        auto n = [&](const char* k, const Opt<int>& wv, const Opt<int>& hv, int def) {
            if (differs(wv, hv)) pt.add(k, std::to_string(*wv), std::to_string(hv.value_or(def)), std::string(k) + " " + show(hv) + " -> " + show(wv));
        };
        b("enabled", w.enabled, h.enabled, false);
        b("respect_focus_assist", w.respect_focus_assist, h.respect_focus_assist, true);
        b("show_body", w.show_body, h.show_body, true);
        n("rate_per_minute", w.rate_per_minute, h.rate_per_minute, 20);
        n("rate_per_app_per_minute", w.rate_per_app_per_minute, h.rate_per_app_per_minute, 6);
        if (differs(w.apps, h.apps)) pt.add("apps", apps_json(*w.apps), apps_json(h.apps.value_or(std::vector<NotifyApp>{})), "per-app rules (" + std::to_string(w.apps->size()) + ")");
        if (pt.any()) {
            unread("GET /api/settings/notifications", "notifications");
            Step s; s.key = "notifications";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "notifications: " : ", ") + c;
            s.call = {"POST", "/api/settings/notifications", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/notifications")) s.undo = {"POST", "/api/settings/notifications", "{" + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
    }

    // [hotkeys]: wsmd refuses a chord another action holds, so a swap first clears the action that gives one up.
    {
        auto have_chord = [&](const std::string& a) -> Opt<std::string> {
            for (auto& kv : have.hotkeys.chords) if (kv.first == a) return kv.second;
            return std::nullopt;
        };
        std::vector<std::pair<std::string, std::string>> changing;
        for (auto& kv : want.hotkeys.chords) { auto h = have_chord(kv.first); if (!h || *h != kv.second) changing.push_back(kv); }
        for (auto& kv : changing) {
            const auto h = have_chord(kv.first);
            if (!h || h->empty()) continue;
            bool taken = false;
            for (auto& other : changing) if (other.first != kv.first && other.second == *h) taken = true;
            if (!taken) continue;
            Step s; s.key = "hotkeys." + kv.first; s.summary = "hotkeys." + kv.first + ": \"" + *h + "\" -> \"\" (freed for another action)";
            s.call = {"POST", "/api/settings/hotkeys", "{\"action\":" + mj::quote(kv.first) + ",\"chord\":\"\"}"};
            s.undo = {"POST", "/api/settings/hotkeys", "{\"action\":" + mj::quote(kv.first) + ",\"chord\":" + mj::quote(*h) + "}"};
            p.steps.push_back(std::move(s));
        }
        for (auto& kv : changing) {
            const auto h = have_chord(kv.first);
            Step s; s.key = "hotkeys." + kv.first; s.summary = "hotkeys." + kv.first + ": " + show(h) + " -> \"" + kv.second + "\"";
            s.call = {"POST", "/api/settings/hotkeys", "{\"action\":" + mj::quote(kv.first) + ",\"chord\":" + mj::quote(kv.second) + "}"};
            if (h) s.undo = {"POST", "/api/settings/hotkeys", "{\"action\":" + mj::quote(kv.first) + ",\"chord\":" + mj::quote(*h) + "}"};
            p.steps.push_back(std::move(s));
        }
    }

    // [files]
    onoff_step(p, "files.windows_drives", want.files.windows_drives, have.files.windows_drives, "/api/share");
    if (differs(want.files.mac_files, have.files.mac_files)) {
        Step s; s.key = "files.mac_files"; s.summary = "files.mac_files: " + show(have.files.mac_files) + " -> " + show(want.files.mac_files);
        s.call = {"POST", *want.files.mac_files ? "/api/files/start" : "/api/files/stop", ""};
        s.undo = {"POST", *want.files.mac_files ? "/api/files/stop" : "/api/files/start", ""};
        s.needs_mac = *want.files.mac_files;
        s.deferred = s.needs_mac && !live.mac_running;
        p.steps.push_back(std::move(s));
    }

    // [network]
    {
        auto same_adapter = [&](const std::string& want_a, const std::string& have_id) {
            if (want_a == have_id) return true;
            for (auto& a : live.adapters) if (a.first == have_id && a.second == want_a) return true;
            return false;
        };
        const bool mode_diff = differs(want.network.mode, have.network.mode);
        const bool adapter_diff = want.network.adapter && want.network.mode.value_or(have.network.mode.value_or("nat")) == "bridged" &&
                                  !same_adapter(*want.network.adapter, have.network.adapter.value_or(""));
        if (mode_diff || adapter_diff) {
            Step s; s.key = "network.mode";
            const std::string m = want.network.mode.value_or(have.network.mode.value_or("nat"));
            s.summary = "network.mode: " + show(have.network.mode) + " -> \"" + m + "\"" + (adapter_diff ? " on " + *want.network.adapter : "");
            std::string body = "{\"mode\":" + mj::quote(m);
            if (want.network.adapter) body += ",\"adapter\":" + mj::quote(*want.network.adapter);
            s.call = {"POST", "/api/net/mode", body + "}"};
            if (have.network.mode) s.undo = {"POST", "/api/net/mode", "{\"mode\":" + mj::quote(*have.network.mode) + ",\"adapter\":" + mj::quote(have.network.adapter.value_or("")) + "}"};
            s.restart_needed = true;
            p.steps.push_back(std::move(s));
        }
        if (want.network.forwards) {
            const auto& hv = have.network.forwards ? *have.network.forwards : std::vector<Forward>{};
            for (auto& f : *want.network.forwards) {
                const Forward* cur = nullptr;
                for (auto& h : hv) if (h.same_port(f)) cur = &h;
                if (cur && *cur == f) continue;
                if (cur) {
                    Step r; r.key = "network.forward[" + forward_name(f) + "]";
                    r.summary = "network.forward: replace PC port " + forward_name(f) + " (Mac port " + std::to_string(cur->guest) + " -> " + std::to_string(f.guest) + ")";
                    r.call = {"POST", "/api/net/forward/remove", "{\"host\":" + std::to_string(cur->host) + ",\"proto\":" + mj::quote(cur->proto) + "}"};
                    r.undo = {"POST", "/api/net/forward", forward_json(*cur)};
                    p.steps.push_back(std::move(r));
                }
                Step s; s.key = "network.forward[" + forward_name(f) + "]";
                s.summary = "network.forward: PC " + f.bind + ":" + std::to_string(f.host) + " -> Mac " + std::to_string(f.guest) + " (" + f.proto + ")";
                s.call = {"POST", "/api/net/forward", forward_json(f)};
                s.undo = {"POST", "/api/net/forward/remove", "{\"host\":" + std::to_string(f.host) + ",\"proto\":" + mj::quote(f.proto) + "}"};
                p.steps.push_back(std::move(s));
            }
            if (want.network.prune_forwards.value_or(false))
                for (auto& h : hv) {
                    bool listed = false;
                    for (auto& f : *want.network.forwards) if (f.same_port(h)) listed = true;
                    if (listed) continue;
                    Step s; s.key = "network.forward[" + forward_name(h) + "]";
                    s.summary = "network.forward: remove PC port " + forward_name(h) + " (not in wsm.toml, prune_forwards = true)";
                    s.call = {"POST", "/api/net/forward/remove", "{\"host\":" + std::to_string(h.host) + ",\"proto\":" + mj::quote(h.proto) + "}"};
                    s.undo = {"POST", "/api/net/forward", forward_json(h)};
                    p.steps.push_back(std::move(s));
                }
        }
    }

    // [integration] (app library: Start menu folder, shortcuts, Explorer menu, file types)
    {
        const auto& w = want.integration; const auto& h = have.integration;
        Patch pt;
        if (differs(w.start_menu_folder, h.start_menu_folder)) pt.add("start_menu_folder", mj::quote(*w.start_menu_folder), mj::quote(h.start_menu_folder.value_or("Mac Apps")), "start_menu_folder " + show(h.start_menu_folder) + " -> " + show(w.start_menu_folder));
        if (differs(w.desktop_shortcuts, h.desktop_shortcuts)) pt.add("desktop_shortcuts", yesno(*w.desktop_shortcuts), yesno(h.desktop_shortcuts.value_or(true)), "desktop_shortcuts " + show(h.desktop_shortcuts) + " -> " + show(w.desktop_shortcuts));
        if (differs(w.context_menu, h.context_menu)) pt.add("context_menu", yesno(*w.context_menu), yesno(h.context_menu.value_or(true)), "context_menu " + show(h.context_menu) + " -> " + show(w.context_menu));
        if (w.open_with) {
            auto sorted = [](std::vector<std::string> v) { std::sort(v.begin(), v.end()); return v; };
            if (!h.open_with || sorted(*w.open_with) != sorted(*h.open_with))
                pt.add("open_with", strings_json(*w.open_with), strings_json(h.open_with.value_or(std::vector<std::string>{".dmg", ".pkg", ".app"})), "open_with " + strings_json(*w.open_with));
        }
        if (pt.any()) {
            unread("GET /api/settings/integration", "integration");
            Step s; s.key = "integration";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "integration: " : ", ") + c;
            s.call = {"POST", "/api/settings/integration", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/integration")) s.undo = {"POST", "/api/settings/integration", "{" + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
    }

    // [windows]: the canvas display switches live (screendumps); its fast VNC source needs macOS started again.
    {
        const auto& w = want.windows; const auto& h = have.windows;
        Patch pt;
        if (differs(w.canvas, h.canvas)) pt.add("mode", mj::quote(*w.canvas), mj::quote(h.canvas.value_or("off")), "canvas " + show(h.canvas) + " -> " + show(w.canvas));
        if (differs(w.canvas_source, h.canvas_source))
            pt.add("source", mj::quote(*w.canvas_source), mj::quote(h.canvas_source.value_or("auto")), "canvas_source " + show(h.canvas_source) + " -> " + show(w.canvas_source));
        if (pt.any()) {
            Step s; s.key = "windows.canvas";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "windows: " : ", ") + c;
            s.call = {"POST", "/api/settings/canvas-display", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/canvas-display")) s.undo = {"POST", "/api/settings/canvas-display", "{" + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
    }
    // [shell]
    onoff_step(p, "shell.iconic_thumbnails", want.shell.iconic_thumbnails, have.shell.iconic_thumbnails, "/api/settings/iconic-thumbnails");
    onoff_step(p, "shell.sharper_scaling", want.shell.sharper_scaling, have.shell.sharper_scaling, "/api/settings/native-resample");
    if (differs(want.shell.full_session_shortcut, have.shell.full_session_shortcut)) {
        Step s; s.key = "shell.full_session_shortcut"; s.summary = "shell.full_session_shortcut: " + show(have.shell.full_session_shortcut) + " -> " + show(want.shell.full_session_shortcut);
        s.call = {"POST", "/api/session/shortcut", yesno(*want.shell.full_session_shortcut)};
        s.undo = {"POST", "/api/session/shortcut", yesno(!*want.shell.full_session_shortcut)};
        p.steps.push_back(std::move(s));
    }

    // [snapshots]: one POST {"action":"settings", ...} with every field (wsmd keeps the ones it is not sent).
    {
        const auto& w = want.snapshots; const auto& h = have.snapshots;
        Patch pt;
        if (differs(w.keep_auto_points, h.keep_auto_points)) pt.add("max_auto", std::to_string(*w.keep_auto_points), std::to_string(h.keep_auto_points.value_or(3)), "keep_auto_points " + show(h.keep_auto_points) + " -> " + show(w.keep_auto_points));
        if (differs(w.reserve_gb, h.reserve_gb)) pt.add("reserve_gb", std::to_string(*w.reserve_gb), std::to_string(h.reserve_gb.value_or(0)), "reserve_gb " + show(h.reserve_gb) + " -> " + show(w.reserve_gb));
        if (differs(w.before_wsm_update, h.before_wsm_update)) pt.add("auto_update", yesno(*w.before_wsm_update), yesno(h.before_wsm_update.value_or(true)), "before_wsm_update " + show(h.before_wsm_update) + " -> " + show(w.before_wsm_update));
        if (differs(w.before_repair, h.before_repair)) pt.add("auto_repair", yesno(*w.before_repair), yesno(h.before_repair.value_or(true)), "before_repair " + show(h.before_repair) + " -> " + show(w.before_repair));
        if (differs(w.safety_before_restore, h.safety_before_restore)) pt.add("safety_before_restore", yesno(*w.safety_before_restore), yesno(h.safety_before_restore.value_or(true)), "safety_before_restore " + show(h.safety_before_restore) + " -> " + show(w.safety_before_restore));
        if (pt.any()) {
            unread("GET /api/snapshots", "snapshots");
            Step s; s.key = "snapshots";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "snapshots: " : ", ") + c;
            s.call = {"POST", "/api/snapshots", "{\"action\":\"settings\"," + pt.fwd + "}"};
            if (live.readable("GET /api/snapshots")) s.undo = {"POST", "/api/snapshots", "{\"action\":\"settings\"," + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
    }

    // [memory]: adaptive memory at once; release is a QEMU device setting (the next start of macOS).
    {
        const auto& w = want.memory; const auto& h = have.memory;
        Patch pt;
        if (differs(w.adaptive, h.adaptive)) pt.add("adaptive", yesno(*w.adaptive), yesno(h.adaptive.value_or(true)), "adaptive " + show(h.adaptive) + " -> " + show(w.adaptive));
        if (differs(w.limit_mib, h.limit_mib)) pt.add("limit_mib", std::to_string(*w.limit_mib), std::to_string(h.limit_mib.value_or(0)), "limit_mib " + show(h.limit_mib) + " -> " + show(w.limit_mib));
        const bool release = differs(w.release, h.release);
        if (release) pt.add("release", mj::quote(*w.release), mj::quote(h.release.value_or("auto")), "release " + show(h.release) + " -> " + show(w.release));
        if (pt.any()) {
            unread("GET /api/settings/memory", "memory");
            Step s; s.key = "memory";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "memory: " : ", ") + c;
            s.call = {"POST", "/api/settings/memory", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/settings/memory")) s.undo = {"POST", "/api/settings/memory", "{" + pt.back + "}"};
            s.restart_needed = release;
            p.steps.push_back(std::move(s));
        }
    }

    // [devices]: wsmd merges partial objects. QEMU devices (bus, audio, camera, Wi-Fi status) apply at the next macOS
    // start; input rules and USB choices apply at once, so they are separate steps.
    {
        const auto& w = want.devices; const auto& h = have.devices;
        const bool readable = live.readable("GET /api/settings/devices");
        Patch pt;
        if (differs(w.bus, h.bus)) pt.add("bus", yesno(*w.bus), yesno(h.bus.value_or(false)), "bus " + show(h.bus) + " -> " + show(w.bus));
        if (differs(w.wifi_status, h.wifi_status)) pt.add("wifi_status", yesno(*w.wifi_status), yesno(h.wifi_status.value_or(false)), "wifi_status " + show(h.wifi_status) + " -> " + show(w.wifi_status));
        Patch au, cam;
        if (differs(w.audio_enabled, h.audio_enabled)) au.add("enabled", yesno(*w.audio_enabled), yesno(h.audio_enabled.value_or(false)), "audio.enabled " + show(h.audio_enabled) + " -> " + show(w.audio_enabled));
        if (differs(w.audio_output, h.audio_output)) au.add("output", mj::quote(*w.audio_output), mj::quote(h.audio_output.value_or("default")), "audio.output " + show(h.audio_output) + " -> " + show(w.audio_output));
        if (differs(w.audio_input, h.audio_input)) au.add("input", mj::quote(*w.audio_input), mj::quote(h.audio_input.value_or("default")), "audio.input " + show(h.audio_input) + " -> " + show(w.audio_input));
        if (differs(w.camera_mode, h.camera_mode)) cam.add("mode", mj::quote(*w.camera_mode), mj::quote(h.camera_mode.value_or("off")), "camera.mode " + show(h.camera_mode) + " -> " + show(w.camera_mode));
        if (differs(w.camera_device, h.camera_device)) cam.add("device", mj::quote(*w.camera_device), mj::quote(h.camera_device.value_or("default")), "camera.device " + show(h.camera_device) + " -> " + show(w.camera_device));
        if (differs(w.camera_transfer, h.camera_transfer)) cam.add("transfer", mj::quote(*w.camera_transfer), mj::quote(h.camera_transfer.value_or("iso")), "camera.transfer " + show(h.camera_transfer) + " -> " + show(w.camera_transfer));
        if (au.any()) { pt.fwd += (pt.fwd.empty() ? "" : ",") + ("\"audio\":{" + au.fwd + "}"); pt.back += (pt.back.empty() ? "" : ",") + ("\"audio\":{" + au.back + "}"); for (auto& c : au.changed) pt.changed.push_back(c); }
        if (cam.any()) { pt.fwd += (pt.fwd.empty() ? "" : ",") + ("\"camera\":{" + cam.fwd + "}"); pt.back += (pt.back.empty() ? "" : ",") + ("\"camera\":{" + cam.back + "}"); for (auto& c : cam.changed) pt.changed.push_back(c); }
        if (pt.any()) {
            unread("GET /api/settings/devices", "devices");
            Step s; s.key = "devices";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "devices: " : ", ") + c;
            s.call = {"POST", "/api/settings/devices", "{" + pt.fwd + "}"};
            if (readable) s.undo = {"POST", "/api/settings/devices", "{" + pt.back + "}"};
            s.restart_needed = true;
            p.steps.push_back(std::move(s));
        }
        Patch ip;
        if (differs(w.input_enabled, h.input_enabled)) ip.add("enabled", yesno(*w.input_enabled), yesno(h.input_enabled.value_or(false)), "enabled " + show(h.input_enabled) + " -> " + show(w.input_enabled));
        if (w.input_rules && (!h.input_rules || *w.input_rules != *h.input_rules))
            ip.add("rules", input_rules_json(*w.input_rules), input_rules_json(h.input_rules.value_or(std::vector<InputRuleEntry>{})), std::to_string(w.input_rules->size()) + " rule(s)");
        if (ip.any()) {
            unread("GET /api/settings/devices", "devices.input");
            Step s; s.key = "devices.input";
            for (auto& c : ip.changed) s.summary += (s.summary.empty() ? "devices.input: " : ", ") + c;
            s.call = {"POST", "/api/settings/devices", "{\"input\":{" + ip.fwd + "}}"};
            if (readable) s.undo = {"POST", "/api/settings/devices", "{\"input\":{" + ip.back + "}}"};
            p.steps.push_back(std::move(s));
        }
        if (w.usb_remember) {
            const auto want_r = remembered(*w.usb_remember);
            const auto have_r = remembered(h.usb_remember.value_or(std::vector<UsbRemember>{}));
            if (!h.usb_remember || want_r != have_r) {
                unread("GET /api/settings/devices", "devices.usb.remember");
                Step s; s.key = "devices.usb.remember";
                s.summary = "devices.usb.remember: " + std::to_string(have_r.size()) + " -> " + std::to_string(want_r.size()) + " remembered USB device(s)";
                s.call = {"POST", "/api/settings/devices", "{\"usb_remember\":" + remember_json(want_r) + "}"};
                if (readable) s.undo = {"POST", "/api/settings/devices", "{\"usb_remember\":" + remember_json(have_r) + "}"};
                p.steps.push_back(std::move(s));
            }
        }
    }

    // [apps]: library settings, then installs, policies, and (only with remove_unlisted) removals.
    {
        const auto& w = want.apps; const auto& h = have.apps;
        Patch pt;
        if (differs(w.update_policy, h.update_policy)) pt.add("update_policy", mj::quote(*w.update_policy), mj::quote(h.update_policy.value_or("ask")), "update_policy " + show(h.update_policy) + " -> " + show(w.update_policy));
        if (differs(w.update_check, h.update_check)) pt.add("update_check", mj::quote(*w.update_check), mj::quote(h.update_check.value_or("daily")), "update_check " + show(h.update_check) + " -> " + show(w.update_check));
        if (differs(w.update_time, h.update_time)) pt.add("update_time", mj::quote(*w.update_time), mj::quote(h.update_time.value_or("")), "update_time " + show(h.update_time) + " -> " + show(w.update_time));
        if (differs(w.start_vm_for_updates, h.start_vm_for_updates)) pt.add("start_vm", yesno(*w.start_vm_for_updates), yesno(h.start_vm_for_updates.value_or(false)), "start_vm_for_updates " + show(h.start_vm_for_updates) + " -> " + show(w.start_vm_for_updates));
        if (pt.any()) {
            Step s; s.key = "apps";
            for (auto& c : pt.changed) s.summary += (s.summary.empty() ? "apps: " : ", ") + c;
            s.call = {"POST", "/api/library/settings", "{" + pt.fwd + "}"};
            if (live.readable("GET /api/library")) s.undo = {"POST", "/api/library/settings", "{" + pt.back + "}"};
            p.steps.push_back(std::move(s));
        }
        if (w.install) {
            if (!live.apps_known) p.notes.push_back("apps.install: WSM did not list its apps (GET /api/library); every listed app is installed unless it is already there");
            for (auto& e : *w.install) {
                const InstalledApp* cur = nullptr;
                for (auto& a : live.apps) if ((!e.id.empty() && a.id == e.id) || (e.id.empty() && a.source == e.source)) cur = &a;
                const std::string name = e.id.empty() ? e.source : e.id;
                if (!cur) {
                    Step s; s.key = "apps.install[" + name + "]"; s.summary = "install " + name + " from " + e.source;
                    std::string body = "{\"source\":" + mj::quote(e.source);
                    if (!e.id.empty()) body += ",\"id\":" + mj::quote(e.id);
                    if (e.update) body += ",\"policy\":" + mj::quote(*e.update);
                    if (e.version) body += ",\"pin\":" + mj::quote(*e.version);
                    s.call = {"POST", "/api/library/install", body + "}"};
                    if (!e.id.empty()) s.undo = {"POST", "/api/apps/remove", e.id};
                    s.poll = "/api/library/job";
                    // A builtin app only gets its shortcut; the rest needs macOS running (and a download).
                    s.needs_mac = true;
                    s.deferred = false;    // installing may start macOS (the installer wakes it); that is what an install asks for
                    p.steps.push_back(std::move(s));
                    continue;
                }
                const std::string want_policy = e.update.value_or(""), want_pin = e.version.value_or("");
                if ((e.update && cur->policy != want_policy) || cur->pin != want_pin) {
                    Step s; s.key = "apps.install[" + name + "].update";
                    s.summary = name + ": updates " + (cur->policy.empty() ? "default" : cur->policy) + (cur->pin.empty() ? "" : " pinned " + cur->pin) + " -> " +
                                (want_policy.empty() ? "default" : want_policy) + (want_pin.empty() ? "" : " pinned " + want_pin);
                    s.call = {"POST", "/api/library/policy", "{\"id\":" + mj::quote(cur->id) + ",\"policy\":" + mj::quote(want_policy) + ",\"pin\":" + mj::quote(want_pin) + "}"};
                    s.undo = {"POST", "/api/library/policy", "{\"id\":" + mj::quote(cur->id) + ",\"policy\":" + mj::quote(cur->policy) + ",\"pin\":" + mj::quote(cur->pin) + "}"};
                    p.steps.push_back(std::move(s));
                }
            }
            if (w.remove_unlisted.value_or(false) && live.apps_known) {
                for (auto& a : live.apps) {
                    bool listed = false;
                    for (auto& e : *w.install) if ((!e.id.empty() && e.id == a.id) || (e.id.empty() && e.source == a.source)) listed = true;
                    if (listed || a.id.rfind("com.apple.", 0) == 0) continue;
                    Step s; s.key = "apps.remove[" + a.id + "]"; s.summary = "remove " + (a.name.empty() ? a.id : a.name) + " (not in wsm.toml, remove_unlisted = true)";
                    s.call = {"POST", "/api/apps/remove", a.id};
                    p.steps.push_back(std::move(s));
                    p.notes.push_back("removing " + a.id + " cannot be undone by a rollback; it can be installed again");
                }
            }
        }
    }

    // [guest]: one call with the operations the guest check found missing (all of them when it could not check).
    if (want.guest.any()) {
        const auto ops = guest_ops(want.guest);
        const bool start = want.guest.start_vm.value_or(false);
        Step s; s.key = "guest"; s.needs_mac = true; s.poll = "/api/guest/config/job";
        std::string list;
        size_t n = 0;
        for (size_t i = 0; i < ops.size(); ++i) {
            if (live.guest_checked && (i >= live.guest_needed.size() || !live.guest_needed[i])) continue;
            list += std::string(n ? "," : "") + mj::quote(ops[i].line);
            s.summary += (n ? "; " : "guest: ") + ops[i].summary;
            ++n;
        }
        if (n) {
            s.call = {"POST", "/api/guest/config", "{\"mode\":\"apply\",\"ops\":[" + list + "]" + (start && !live.mac_running ? ",\"start_vm\":true" : "") + "}"};
            s.deferred = !live.mac_running && !start;
            if (s.deferred) p.notes.push_back("guest: macOS is off, so [guest] was not checked or applied; run apply again while it runs, or set guest.start_vm = true");
            else if (!live.guest_checked && !live.guest_error.empty())
                p.notes.push_back("guest: could not check what is already in place (" + live.guest_error + "); every listed item runs (each one is idempotent)");
            if (!s.deferred) p.notes.push_back("guest changes (Homebrew, defaults, launch agents, scripts) are not undone by a rollback");
            p.steps.push_back(std::move(s));
        }
    }
    return p;
}

// ---------------------------------------------------------------- export (live state -> wsm.toml)

inline std::string to_toml(const Live& L) {
    using toml::quote; using toml::key;
    const Config& c = L.c;
    std::string o;
    auto line = [&](const std::string& k, const std::string& v) { o += key(k) + " = " + v + "\n"; };
    auto b = [&](const char* k, const Opt<bool>& v) { if (v) line(k, *v ? "true" : "false"); };
    auto i = [&](const char* k, const Opt<int>& v) { if (v) line(k, std::to_string(*v)); };
    auto s = [&](const char* k, const Opt<std::string>& v) { if (v) line(k, quote(*v)); };
    auto arr = [&](const std::vector<std::string>& v) { std::string a = "["; for (size_t k = 0; k < v.size(); ++k) a += (k ? ", " : "") + quote(v[k]); return a + "]"; };

    o += "# wsm.toml: exported from WSM's current settings (wsm config export). Keys you delete stop being managed.\n";
    o += "# Reference: docs/wsmfile.md. Passwords and keys are never written here.\n";
    o += "schema_version = " + std::to_string(kSchemaVersion) + "\n";

    o += "\n[vm]\n";
    if (!c.resources.profiles_enabled.value_or(false)) { i("cpus", c.vm.cpus); i("memory_mib", c.vm.memory_mib); }
    else o += "# cpus and memory_mib are set by [resources.profiles] while profiles are on\n";
    s("gpu", c.vm.gpu); b("auto_start", c.vm.auto_start); b("idle_shutdown", c.vm.idle_shutdown); b("audio_input", c.vm.audio_input);
    if (c.vm.ui_scale) {
        o += "\n[vm.display]\n";
        if (*c.vm.ui_scale == "auto") line("ui_scale", "\"auto\""); else line("ui_scale", *c.vm.ui_scale);
    }

    if (c.vm.extra.mode) {
        const auto& e = c.vm.extra;
        o += "\n[vm.display.extra]\n";
        s("mode", e.mode); i("count", e.count); i("main_monitor", e.main_monitor);
        i("monitor_1", e.monitor[0]); s("size_1", e.size[0]); i("monitor_2", e.monitor[1]); s("size_2", e.size[1]);
    }

    if (c.resources.host_usage || c.resources.profiles_enabled) {
        o += "\n[resources]\n";
        s("host_usage", c.resources.host_usage);
        if (c.resources.profiles_enabled) {
            o += "\n[resources.profiles]\n";
            b("enabled", c.resources.profiles_enabled);
            if (c.resources.lean) line("lean", "{ cpus = " + std::to_string(c.resources.lean->cpus) + ", memory_mib = " + std::to_string(c.resources.lean->memory_mib) + " }");
            if (c.resources.desktop) line("desktop", "{ cpus = " + std::to_string(c.resources.desktop->cpus) + ", memory_mib = " + std::to_string(c.resources.desktop->memory_mib) + " }");
        }
    }

    if (c.apps.update_policy || L.apps_known) {
        o += "\n[apps]\n";
        s("update_policy", c.apps.update_policy); s("update_check", c.apps.update_check); s("update_time", c.apps.update_time);
        b("start_vm_for_updates", c.apps.start_vm_for_updates);
        for (auto& a : L.apps) {
            if (a.source.empty() || a.source == "manual") { o += "# " + (a.name.empty() ? a.id : a.name) + " (" + a.id + ") was added by hand; WSM does not know where it came from\n"; continue; }
            o += "\n[[apps.install]]\n";
            if (!a.id.empty()) line("id", quote(a.id));
            line("source", quote(a.source));
            if (!a.pin.empty()) line("version", quote(a.pin));
            if (!a.policy.empty()) line("update", quote(a.policy));
        }
    }

    if (c.links.rules || c.links.mac_to_windows) {
        o += "\n[links]\n";
        b("mac_to_windows", c.links.mac_to_windows); s("default", c.links.default_target);
        if (c.links.ask_first) line("ask_first", arr(*c.links.ask_first));
        if (c.links.rules) {
            o += "rules = [\n";
            for (auto& r : *c.links.rules) o += "  { match = " + quote(r.match) + ", target = " + quote(r.target) + " },\n";
            o += "]\n";
        }
    }

    if (c.notifications.enabled) {
        const auto& n = c.notifications;
        o += "\n[notifications]\n";
        b("enabled", n.enabled); b("respect_focus_assist", n.respect_focus_assist); b("show_body", n.show_body);
        i("rate_per_minute", n.rate_per_minute); i("rate_per_app_per_minute", n.rate_per_app_per_minute);
        if (n.apps) for (auto& a : *n.apps) o += "\n[[notifications.apps]]\nbundle = " + quote(a.bundle) + "\nmode = " + quote(a.mode) + "\n";
    }

    if (!c.hotkeys.chords.empty()) {
        o += "\n[hotkeys]\n";
        for (auto& kv : c.hotkeys.chords) line(kv.first, quote(kv.second));
    }

    if (c.files.windows_drives || c.files.mac_files) { o += "\n[files]\n"; b("windows_drives", c.files.windows_drives); b("mac_files", c.files.mac_files); }

    if (c.network.mode) {
        o += "\n[network]\n";
        s("mode", c.network.mode);
        if (*c.network.mode == "bridged" && c.network.adapter && !c.network.adapter->empty()) {
            std::string name = *c.network.adapter;
            for (auto& a : L.adapters) if (a.first == name && !a.second.empty()) name = a.second;
            line("adapter", quote(name));
        }
        if (c.network.forwards) for (auto& f : *c.network.forwards) {
            o += "\n[[network.forward]]\nhost = " + std::to_string(f.host) + "\nguest = " + std::to_string(f.guest) + "\n";
            if (f.proto != "tcp") o += "proto = " + quote(f.proto) + "\n";
            if (f.bind != "127.0.0.1") o += "bind = " + quote(f.bind) + "\n";
            if (!f.label.empty()) o += "label = " + quote(f.label) + "\n";
        }
    }

    if (c.integration.start_menu_folder) {
        o += "\n[integration]\n";
        s("start_menu_folder", c.integration.start_menu_folder); b("desktop_shortcuts", c.integration.desktop_shortcuts);
        b("context_menu", c.integration.context_menu);
        if (c.integration.open_with) line("open_with", arr(*c.integration.open_with));
    }

    if (c.shell.iconic_thumbnails || c.shell.sharper_scaling || c.shell.full_session_shortcut) {
        o += "\n[shell]\n";
        b("iconic_thumbnails", c.shell.iconic_thumbnails); b("sharper_scaling", c.shell.sharper_scaling); b("full_session_shortcut", c.shell.full_session_shortcut);
    }

    if (c.windows.canvas || c.windows.canvas_source) {
        o += "\n[windows]\n";
        s("canvas", c.windows.canvas); s("canvas_source", c.windows.canvas_source);
    }

    if (c.snapshots.keep_auto_points) {
        const auto& n = c.snapshots;
        o += "\n[snapshots]\n";
        i("keep_auto_points", n.keep_auto_points); i("reserve_gb", n.reserve_gb); b("before_wsm_update", n.before_wsm_update);
        b("before_repair", n.before_repair); b("safety_before_restore", n.safety_before_restore);
    }

    if (c.devices.bus) {
        const auto& n = c.devices;
        o += "\n[devices]\n";
        b("bus", n.bus); b("wifi_status", n.wifi_status);
        o += "\n[devices.audio]\n"; b("enabled", n.audio_enabled); s("output", n.audio_output); s("input", n.audio_input);
        o += "\n[devices.camera]\n"; s("mode", n.camera_mode); s("device", n.camera_device); s("transfer", n.camera_transfer);
        o += "\n[devices.input]\n"; b("enabled", n.input_enabled);
        if (n.input_rules) {
            o += "rules = [\n";
            for (auto& r : *n.input_rules) o += "  { match = " + quote(r.match) + ", forward = " + quote(r.forward) + " },\n";
            o += "]\n";
        }
        if (n.usb_remember) {
            o += "\n[devices.usb]\nremember = [\n";
            for (auto& r : *n.usb_remember) o += "  { device = " + quote(r.device) + ", choice = " + quote(r.choice) + " },\n";
            o += "]\n";
        }
    }

    if (c.memory.adaptive) {
        o += "\n[memory]\n";
        b("adaptive", c.memory.adaptive); i("limit_mib", c.memory.limit_mib); s("release", c.memory.release);
    }

    o += "\n# [guest] (Homebrew, defaults, launch agents, scripts) is not exported: WSM applies it but does not read it back.\n";
    if (!L.unreadable.empty()) {
        o += "# Not reported by this WSM, so not exported:";
        for (auto& u : L.unreadable) o += " " + u.substr(4);
        o += "\n";
    }
    return o;
}

}  // namespace wsm::wsmfile
