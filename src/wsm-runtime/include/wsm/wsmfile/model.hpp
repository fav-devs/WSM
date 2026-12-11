#pragma once
// The Wsmfile (wsm.toml) settings model: typed sections, validation with precise messages, [include] layering.
// Pure code (no OS calls; file access goes through a loader callback), unit tested on Linux.
// Every key is optional: a key that is not written is not managed, and `wsm config apply` leaves it alone.
// The key list here, docs/wsmfile.md and docs/wsmfile.schema.json must agree (checked by the tests).
#include "wsm/devices/input/policy.hpp"
#include "wsm/hotkeys.hpp"
#include "wsm/wsmfile/toml.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace wsm::wsmfile {

inline constexpr int kSchemaVersion = 1;

using toml::Pos;
template <class T> using Opt = std::optional<T>;

struct Diag {
    enum class Sev { Error, Warning } sev = Sev::Error;
    Pos pos;
    std::string path;      // dotted key, e.g. "vm.cpus" or "apps.install[2].source"
    std::string message;
};

// ---------------------------------------------------------------- the typed model

struct Size { int cpus = 0, memory_mib = 0; bool operator==(const Size&) const = default; };

// [vm.display.extra]: real extra Mac displays for Desktop mode (docs/multi-display.md), applied at the next macOS start.
struct ExtraDisplays {
    Opt<std::string> mode;           // off | auto | on
    Opt<int> count, main_monitor;    // 1..2 extra displays; Windows monitor of the main Mac display (default 0; -1 = where Desktop mode opens)
    Opt<int> monitor[2];             // Windows monitor of extra display 1 / 2 (-1 = the next free one)
    Opt<std::string> size[2];        // "auto" (the monitor's own size) or "WxH" pixels
};
struct Vm {
    Opt<int> cpus, memory_mib;
    Opt<std::string> gpu;            // "auto" or "vendor:device" (hex, e.g. "10de:2684")
    Opt<bool> auto_start, idle_shutdown, audio_input;
    Opt<std::string> ui_scale;       // "auto" or "100".."300" in steps of 25
    ExtraDisplays extra;
};

struct Resources {
    Opt<std::string> host_usage;     // balanced | low | unlimited
    Opt<bool> profiles_enabled;
    Opt<Size> lean, desktop;
};

struct AppEntry {
    std::string id;                  // bundle id
    std::string source;              // builtin:/Applications/X.app | cask:token | mas:123 | url:https://... | file:C:\...
    Opt<std::string> version;        // pin: never update past this version
    Opt<std::string> update;         // auto | ask | off (default: apps.update_policy)
    Pos pos;
};
struct Apps {
    Opt<std::string> update_policy;  // auto | ask | off
    Opt<std::string> update_check;   // daily | weekly | off
    Opt<std::string> update_time;    // "HH:MM" local time, or "" (any time the Mac runs)
    Opt<bool> start_vm_for_updates, remove_unlisted;
    Opt<std::vector<AppEntry>> install;
};

struct LinkRule { std::string match, target; bool operator==(const LinkRule&) const = default; };
struct Links {
    Opt<bool> mac_to_windows;
    Opt<std::string> default_target; // windows | mac
    Opt<std::vector<std::string>> ask_first;
    Opt<std::vector<LinkRule>> rules;
};

struct NotifyApp { std::string bundle, mode; bool operator==(const NotifyApp&) const = default; };
struct Notifications {
    Opt<bool> enabled, respect_focus_assist, show_body;
    Opt<int> rate_per_minute, rate_per_app_per_minute;
    Opt<std::vector<NotifyApp>> apps;
};

struct Hotkeys { std::vector<std::pair<std::string, std::string>> chords; };   // action key -> normalized chord ("" = off)

struct Files { Opt<bool> windows_drives, mac_files; };

struct Forward {
    std::string proto = "tcp", bind = "127.0.0.1", label;
    int host = 0, guest = 0;
    bool same_port(const Forward& o) const { return proto == o.proto && host == o.host; }
    bool operator==(const Forward& o) const { return proto == o.proto && bind == o.bind && host == o.host && guest == o.guest && label == o.label; }
};
struct Network {
    Opt<std::string> mode, adapter;
    Opt<std::vector<Forward>> forwards;
    Opt<bool> prune_forwards;
};

struct Integration {
    Opt<std::string> start_menu_folder;
    Opt<bool> desktop_shortcuts, context_menu;
    Opt<std::vector<std::string>> open_with;   // subset of .dmg .pkg .app
};

struct DefaultsEntry { std::string domain, key, type, value; bool current_host = false; Pos pos; };
struct LaunchAgent { std::string label; std::vector<std::string> program; bool run_at_load = true, keep_alive = false; Pos pos; };
struct Script { std::string name, run = "once", body; Pos pos; };
struct Guest {
    Opt<bool> start_vm, command_line_tools, homebrew;
    Opt<std::vector<std::string>> brew;
    std::vector<DefaultsEntry> defaults;
    std::vector<LaunchAgent> launch_agents;
    std::vector<Script> scripts;
    bool any() const { return command_line_tools || homebrew || brew || !defaults.empty() || !launch_agents.empty() || !scripts.empty(); }
};

struct Shell { Opt<bool> iconic_thumbnails, sharper_scaling, full_session_shortcut; };

// [windows]: window mode (docs/canvas-display.md). canvas: off | auto | on (default off); canvas_source: auto | vnc | screendump.
struct WindowMode { Opt<std::string> canvas, canvas_source; };

struct Snapshots { Opt<int> keep_auto_points, reserve_gb; Opt<bool> before_wsm_update, before_repair, safety_before_restore; };

// [devices]: virtual devices for the Mac (docs/virtual-devices.md), wsmd's GET/POST /api/settings/devices.
struct InputRuleEntry { std::string match, forward; bool operator==(const InputRuleEntry&) const = default; };
struct UsbRemember { std::string device, choice; bool operator==(const UsbRemember&) const = default; };
struct Devices {
    Opt<bool> bus, wifi_status;
    Opt<bool> audio_enabled; Opt<std::string> audio_output, audio_input;
    Opt<std::string> camera_mode, camera_device, camera_transfer;
    Opt<bool> input_enabled; Opt<std::vector<InputRuleEntry>> input_rules;
    Opt<std::vector<UsbRemember>> usb_remember;
};

// [memory]: adaptive memory (docs/adaptive-memory.md), wsmd's GET/POST /api/settings/memory.
struct Memory {
    Opt<bool> adaptive;
    Opt<int> limit_mib;              // 0 = no limit, else 2048 or more
    Opt<std::string> release;        // auto | trim | trim-reset | off (balloon= in vm.toml; next start of macOS)
};

struct Config {
    int schema_version = kSchemaVersion;
    Vm vm;
    Resources resources;
    Apps apps;
    Links links;
    Notifications notifications;
    Hotkeys hotkeys;
    Files files;
    Network network;
    Integration integration;
    Guest guest;
    Shell shell;
    WindowMode windows;
    Snapshots snapshots;
    Devices devices;
    Memory memory;
};

// ---------------------------------------------------------------- helpers

namespace detail {

inline std::string lower(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }

inline size_t edit_distance(const std::string& a, const std::string& b) {
    std::vector<size_t> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
    for (size_t i = 1; i <= a.size(); ++i) {
        cur[0] = i;
        for (size_t j = 1; j <= b.size(); ++j)
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (std::tolower(a[i - 1]) == std::tolower(b[j - 1]) ? 0 : 1)});
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

inline std::string suggest(const std::string& k, const std::vector<std::string>& known) {
    std::string best; size_t bd = 99;
    for (auto& c : known) { const size_t d = edit_distance(k, c); if (d < bd) { bd = d; best = c; } }
    if (bd <= std::max<size_t>(2, k.size() / 3)) return best;
    // A shortened or lengthened name: keep_auto -> keep_auto_points, ui -> (nothing: too short).
    if (k.size() >= 4) for (auto& c : known) if (c.rfind(k, 0) == 0 || k.rfind(c, 0) == 0) return c;
    return {};
}

// Keys that hold credentials must never be written in wsm.toml (it is meant to be shared and committed).
inline bool secret_key_name(const std::string& k) {
    const std::string l = lower(k);
    for (const char* w : {"password", "passwd", "passphrase", "secret", "token", "apikey", "api_key", "api-key", "private_key", "private-key", "credential"})
        if (l.find(w) != std::string::npos) return true;
    return false;
}
inline bool secret_value(const std::string& v) {
    return v.find("-----BEGIN") != std::string::npos && v.find("PRIVATE KEY") != std::string::npos;
}

inline bool bundle_id_ok(const std::string& s) {
    if (s.empty() || s.size() > 255 || s.front() == '.' || s.back() == '.') return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
inline bool host_pattern_ok(const std::string& p) {      // same rule as link_rules.hpp valid_pattern
    if (p.empty() || p.size() > 253) return false;
    for (unsigned char c : p) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '*' || c == '=')) return false;
    return true;
}
inline bool hhmm_ok(const std::string& s) {
    if (s.empty()) return true;
    if (s.size() != 5 || s[2] != ':' || !std::isdigit(static_cast<unsigned char>(s[0])) || !std::isdigit(static_cast<unsigned char>(s[1])) ||
        !std::isdigit(static_cast<unsigned char>(s[3])) || !std::isdigit(static_cast<unsigned char>(s[4]))) return false;
    return (s[0] - '0') * 10 + (s[1] - '0') < 24 && (s[3] - '0') * 10 + (s[4] - '0') < 60;
}
inline bool gpu_ok(const std::string& s) {
    if (s == "auto") return true;
    if (s.size() != 9 || s[4] != ':') return false;
    for (size_t i = 0; i < 9; ++i) if (i != 4 && !std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    return true;
}
// A defaults domain or key: printable, no quotes or shell metacharacters the guest helper would have to escape.
inline bool defaults_word_ok(const std::string& s) {
    if (s.empty() || s.size() > 200) return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == ' ')) return false;
    return true;
}
inline bool label_ok(const std::string& s) {
    if (s.empty() || s.size() > 120) return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
inline bool brew_name_ok(const std::string& s) {
    if (s.empty() || s.size() > 100 || s[0] == '-') return false;
    for (unsigned char c : s) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '@' || c == '+' || c == '/')) return false;
    return true;
}

// Validates an apps.install source; `kind` gets the part before ':'.
inline bool source_ok(const std::string& s, std::string& kind, std::string& why) {
    const auto c = s.find(':');
    if (c == std::string::npos) { why = "a source looks like cask:firefox, mas:497799835, url:https://..., file:C:\\Downloads\\App.dmg or builtin:/Applications/Safari.app"; return false; }
    kind = s.substr(0, c);
    const std::string ref = s.substr(c + 1);
    if (kind == "cask") { if (!brew_name_ok(ref) || ref.find('/') != std::string::npos) { why = "a cask token has only letters, digits, '-', '_', '.' and '@'"; return false; } return true; }
    if (kind == "mas") { if (ref.empty() || ref.size() > 12 || !std::all_of(ref.begin(), ref.end(), [](char x) { return std::isdigit(static_cast<unsigned char>(x)); })) { why = "a Mac App Store id is a number (the digits after /id in its apps.apple.com link)"; return false; } return true; }
    if (kind == "url") {
        if (ref.rfind("https://", 0) != 0) { why = "a download url must start with https://"; return false; }
        if (ref.size() > 2048 || ref.find_first_of(" \t\"'`\\") != std::string::npos) { why = "the url contains spaces or quotes"; return false; }
        return true;
    }
    if (kind == "file") { if (ref.empty()) { why = "file: needs a path on this PC"; return false; } return true; }
    if (kind == "builtin") {
        if (ref.rfind("/Applications/", 0) != 0 && ref.rfind("/System/Applications/", 0) != 0) { why = "builtin: takes an app that ships with macOS, e.g. builtin:/System/Applications/Calculator.app"; return false; }
        if (ref.size() < 5 || ref.compare(ref.size() - 4, 4, ".app") != 0 || ref.find("..") != std::string::npos) { why = "builtin: must name a .app"; return false; }
        return true;
    }
    why = "unknown source type '" + kind + "' (use cask, mas, url, file or builtin)";
    return false;
}

}  // namespace detail

// ---------------------------------------------------------------- reading a table with known keys

// Wraps one TOML table: every key read is remembered, finish() reports the rest as unknown (with a suggestion).
class Reader {
public:
    Reader(const toml::Value& t, std::string path, std::vector<Diag>& d) : t_(t), path_(std::move(path)), d_(d) {}

    std::string at(const std::string& k) const { return path_.empty() ? k : path_ + "." + k; }
    const toml::Value* raw(const std::string& k) { known_.push_back(k); return t_.get(k); }

    void error(const toml::Value& v, const std::string& k, std::string m) { d_.push_back({Diag::Sev::Error, v.pos, at(k), std::move(m)}); }
    void warn(const toml::Value& v, const std::string& k, std::string m) { d_.push_back({Diag::Sev::Warning, v.pos, at(k), std::move(m)}); }
    void type_error(const toml::Value& v, const std::string& k, const std::string& want) {
        error(v, k, "must be " + want + ", not " + (v.is_arr() ? "an array" : v.is_tab() ? "a table" : std::string("a ") + toml::type_name(v.t)));
    }

    void boolean(const std::string& k, Opt<bool>& out) {
        if (auto* v = raw(k)) { if (v->is_bool()) out = v->b; else type_error(*v, k, "true or false"); }
    }
    void integer(const std::string& k, Opt<int>& out, int64_t lo, int64_t hi, const char* unit = "") {
        auto* v = raw(k);
        if (!v) return;
        if (!v->is_int()) { type_error(*v, k, "a whole number"); return; }
        if (v->i < lo || v->i > hi) { error(*v, k, "must be between " + std::to_string(lo) + " and " + std::to_string(hi) + unit + " (got " + std::to_string(v->i) + ")"); return; }
        out = static_cast<int>(v->i);
    }
    void string(const std::string& k, Opt<std::string>& out, size_t max_len = 512) {
        auto* v = raw(k);
        if (!v) return;
        if (!v->is_str()) { type_error(*v, k, "a string"); return; }
        if (v->s.size() > max_len) { error(*v, k, "is longer than " + std::to_string(max_len) + " characters"); return; }
        out = v->s;
    }
    void choice(const std::string& k, Opt<std::string>& out, const std::vector<std::string>& allowed) {
        auto* v = raw(k);
        if (!v) return;
        if (!v->is_str()) { type_error(*v, k, "a string"); return; }
        if (std::find(allowed.begin(), allowed.end(), v->s) == allowed.end()) {
            std::string list; for (auto& a : allowed) list += (list.empty() ? "" : ", ") + ("\"" + a + "\"");
            const std::string closest = detail::suggest(v->s, allowed);
            error(*v, k, "must be one of " + list + " (got \"" + v->s + "\")" + (closest.empty() ? "" : "; did you mean \"" + closest + "\"?"));
            return;
        }
        out = v->s;
    }
    void strings(const std::string& k, Opt<std::vector<std::string>>& out, const std::function<bool(const std::string&)>& ok, const char* what, size_t max = 500) {
        auto* v = raw(k);
        if (!v) return;
        if (!v->is_arr()) { type_error(*v, k, "an array of strings"); return; }
        if (v->a.size() > max) { error(*v, k, "has more than " + std::to_string(max) + " entries"); return; }
        std::vector<std::string> o;
        bool good = true;
        for (size_t i = 0; i < v->a.size(); ++i) {
            const auto& e = v->a[i];
            const std::string p = k + "[" + std::to_string(i) + "]";
            if (!e.is_str()) { type_error(e, p, "a string"); good = false; continue; }
            if (!ok(e.s)) { error(e, p, std::string("\"") + e.s + "\" is not " + what); good = false; continue; }
            if (std::find(o.begin(), o.end(), e.s) != o.end()) { warn(e, p, "\"" + e.s + "\" is listed twice"); continue; }
            o.push_back(e.s);
        }
        if (good) out = std::move(o);
    }
    // Sub-table (or nullptr, with an error when the key is something else).
    const toml::Value* table(const std::string& k) {
        auto* v = raw(k);
        if (v && !v->is_tab()) { type_error(*v, k, "a table"); return nullptr; }
        return v;
    }
    // Array of tables (written as [[k]] or k = [{...}, {...}]).
    const toml::Value* tables(const std::string& k) {
        auto* v = raw(k);
        if (!v) return nullptr;
        if (!v->is_arr()) { type_error(*v, k, "an array of tables ([[" + at(k) + "]])"); return nullptr; }
        for (size_t i = 0; i < v->a.size(); ++i)
            if (!v->a[i].is_tab()) { type_error(v->a[i], k + "[" + std::to_string(i) + "]", "a table"); return nullptr; }
        return v;
    }

    void finish() {
        for (auto& kv : t_.tab) {
            if (std::find(known_.begin(), known_.end(), kv.first) != known_.end()) continue;
            const toml::Value& v = kv.second;
            Diag d{Diag::Sev::Error, v.key_pos.line ? v.key_pos : v.pos, at(kv.first), ""};
            if (detail::secret_key_name(kv.first)) d.message = "looks like a secret; passwords, tokens and keys never go in wsm.toml (WSM keeps them in its own protected store)";
            else {
                const std::string closest = detail::suggest(kv.first, known_);
                d.message = "unknown key" + (closest.empty() ? std::string(path_.empty() ? " (not a wsm.toml section)" : "") : "; did you mean '" + at(closest) + "'?");
            }
            d_.push_back(std::move(d));
        }
    }

private:
    const toml::Value& t_;
    std::string path_;
    std::vector<Diag>& d_;
    std::vector<std::string> known_;
};

// ---------------------------------------------------------------- sections

namespace detail {

// True when diagnostics from `from` on hold an error (an entry that already reported its own problem).
inline bool errors_since(const std::vector<Diag>& d, size_t from) {
    for (size_t i = from; i < d.size(); ++i) if (d[i].sev == Diag::Sev::Error) return true;
    return false;
}

inline void read_size(Reader& parent, const std::string& k, Opt<Size>& out, std::vector<Diag>& d) {
    const toml::Value* t = parent.table(k);
    if (!t) return;
    Reader r(*t, parent.at(k), d);
    Opt<int> c, m;
    r.integer("cpus", c, 2, 64);
    r.integer("memory_mib", m, 4096, 1 << 20, " MiB");
    r.finish();
    if (!c || !m) { d.push_back({Diag::Sev::Error, t->pos, parent.at(k), "needs both cpus and memory_mib, e.g. { cpus = 4, memory_mib = 8192 }"}); return; }
    if (*m % 256) d.push_back({Diag::Sev::Warning, t->pos, parent.at(k) + ".memory_mib", "is rounded down to a multiple of 256"});
    out = Size{*c, *m / 256 * 256};
}

inline void read_vm(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "vm", d);
    r.integer("cpus", c.vm.cpus, 2, 64);
    r.integer("memory_mib", c.vm.memory_mib, 4096, 1 << 20, " MiB");
    if (auto* v = r.raw("gpu")) {
        if (!v->is_str()) r.type_error(*v, "gpu", "a string");
        else if (!gpu_ok(lower(v->s))) r.error(*v, "gpu", "must be \"auto\" or a PCI vendor:device id like \"10de:2684\" (see wsm doctor)");
        else c.vm.gpu = lower(v->s);
    }
    r.boolean("auto_start", c.vm.auto_start);
    r.boolean("idle_shutdown", c.vm.idle_shutdown);
    r.boolean("audio_input", c.vm.audio_input);
    if (c.vm.memory_mib && *c.vm.memory_mib % 256) {
        d.push_back({Diag::Sev::Warning, t.get("memory_mib")->pos, "vm.memory_mib", "is rounded down to a multiple of 256"});
        c.vm.memory_mib = *c.vm.memory_mib / 256 * 256;
    }
    if (const toml::Value* disp = r.table("display")) {
        Reader dr(*disp, "vm.display", d);
        if (auto* v = dr.raw("ui_scale")) {
            if (v->is_str() && v->s == "auto") c.vm.ui_scale = "auto";
            else if (v->is_int() && v->i >= 100 && v->i <= 300 && v->i % 25 == 0) c.vm.ui_scale = std::to_string(v->i);
            else dr.error(*v, "ui_scale", "must be \"auto\" or a percentage from 100 to 300 in steps of 25");
        }
        if (const toml::Value* ex = dr.table("extra")) {
            Reader er(*ex, "vm.display.extra", d);
            auto& e = c.vm.extra;
            er.choice("mode", e.mode, {"off", "auto", "on"});
            er.integer("count", e.count, 1, 2);
            er.integer("main_monitor", e.main_monitor, -1, 15);
            for (int i = 0; i < 2; ++i) {
                er.integer("monitor_" + std::to_string(i + 1), e.monitor[i], -1, 15);
                const std::string k = "size_" + std::to_string(i + 1);
                if (auto* v = er.raw(k)) {
                    int w = 0, h = 0; char x = 0;
                    if (!v->is_str()) er.type_error(*v, k, "\"auto\" or \"WIDTHxHEIGHT\"");
                    else if (v->s == "auto") e.size[i] = "auto";
                    else if (std::sscanf(v->s.c_str(), "%d%c%d", &w, &x, &h) == 3 && x == 'x' && w >= 640 && w <= 8192 && h >= 640 && h <= 8192) e.size[i] = std::to_string(w) + "x" + std::to_string(h);
                    else er.error(*v, k, "must be \"auto\" or \"WIDTHxHEIGHT\" in pixels, each 640 to 8192 (like \"1920x1080\")");
                }
            }
            er.finish();
        }
        dr.finish();
    }
    r.finish();
}

inline void read_resources(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "resources", d);
    r.choice("host_usage", c.resources.host_usage, {"balanced", "low", "unlimited"});
    if (const toml::Value* p = r.table("profiles")) {
        Reader pr(*p, "resources.profiles", d);
        pr.boolean("enabled", c.resources.profiles_enabled);
        read_size(pr, "lean", c.resources.lean, d);
        read_size(pr, "desktop", c.resources.desktop, d);
        pr.finish();
        if (c.resources.lean && c.resources.desktop &&
            (c.resources.desktop->cpus < c.resources.lean->cpus || c.resources.desktop->memory_mib < c.resources.lean->memory_mib))
            d.push_back({Diag::Sev::Error, p->pos, "resources.profiles.desktop", "must be at least as large as lean (the desktop profile is the bigger one)"});
    }
    r.finish();
}

inline void read_apps(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "apps", d);
    r.choice("update_policy", c.apps.update_policy, {"auto", "ask", "off"});
    r.choice("update_check", c.apps.update_check, {"daily", "weekly", "off"});
    if (auto* v = r.raw("update_time")) {
        if (!v->is_str()) r.type_error(*v, "update_time", "a string like \"03:30\"");
        else if (!hhmm_ok(v->s)) r.error(*v, "update_time", "must be a 24-hour time like \"03:30\", or \"\" for any time the Mac is running");
        else c.apps.update_time = v->s;
    }
    r.boolean("start_vm_for_updates", c.apps.start_vm_for_updates);
    r.boolean("remove_unlisted", c.apps.remove_unlisted);
    if (const toml::Value* arr = r.tables("install")) {
        std::vector<AppEntry> list;
        std::set<std::string> ids;
        bool good = true;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "apps.install[" + std::to_string(i) + "]";
            const size_t mark = d.size();
            Reader ar(arr->a[i], p, d);
            AppEntry e; e.pos = arr->a[i].pos;
            Opt<std::string> id, src;
            ar.string("id", id, 255);
            ar.string("source", src, 2100);
            ar.string("version", e.version, 64);
            ar.choice("update", e.update, {"auto", "ask", "off"});
            ar.finish();
            if (errors_since(d, mark)) { good = false; continue; }
            if (!src) { d.push_back({Diag::Sev::Error, e.pos, p, "needs a source (cask:..., mas:..., url:..., file:... or builtin:...)"}); good = false; continue; }
            std::string kind, why;
            if (!source_ok(*src, kind, why)) { d.push_back({Diag::Sev::Error, arr->a[i].get("source")->pos, p + ".source", why}); good = false; continue; }
            if (id && !bundle_id_ok(*id)) { d.push_back({Diag::Sev::Error, arr->a[i].get("id")->pos, p + ".id", "\"" + *id + "\" is not a bundle id (like org.mozilla.firefox)"}); good = false; continue; }
            if (!id && kind != "builtin") d.push_back({Diag::Sev::Warning, e.pos, p, "has no id; WSM learns it at the first install, and cannot tell before that whether it is already installed"});
            e.id = id.value_or("");
            e.source = *src;
            const std::string key = e.id.empty() ? e.source : e.id;
            if (!ids.insert(key).second) { d.push_back({Diag::Sev::Error, e.pos, p, "\"" + key + "\" is listed twice"}); good = false; continue; }
            if (e.version && kind == "builtin") d.push_back({Diag::Sev::Warning, arr->a[i].get("version")->pos, p + ".version", "apps that ship with macOS update with macOS; the pin is ignored"});
            list.push_back(std::move(e));
        }
        if (good) c.apps.install = std::move(list);
    }
    r.finish();
}

inline void read_links(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "links", d);
    r.boolean("mac_to_windows", c.links.mac_to_windows);
    r.choice("default", c.links.default_target, {"windows", "mac"});
    r.strings("ask_first", c.links.ask_first, detail::host_pattern_ok, "a host pattern like github.com or *.example.com", 200);
    if (const toml::Value* arr = r.tables("rules")) {
        std::vector<LinkRule> rules;
        bool good = true;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "links.rules[" + std::to_string(i) + "]";
            const size_t mark = d.size();
            Reader lr(arr->a[i], p, d);
            Opt<std::string> m, tg;
            lr.string("match", m, 253);
            lr.choice("target", tg, {"mac", "windows"});
            lr.finish();
            if (errors_since(d, mark)) { good = false; continue; }
            if (!m || !tg) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "needs match and target, e.g. { match = \"github.com\", target = \"mac\" }"}); good = false; continue; }
            if (!host_pattern_ok(*m)) { d.push_back({Diag::Sev::Error, arr->a[i].get("match")->pos, p + ".match", "\"" + *m + "\" is not a host pattern (letters, digits, '.', '-', '*')"}); good = false; continue; }
            rules.push_back({lower(*m), *tg});
        }
        if (rules.size() > 500) { d.push_back({Diag::Sev::Error, arr->pos, "links.rules", "has more than 500 rules"}); good = false; }
        if (good) c.links.rules = std::move(rules);
    }
    r.finish();
}

inline void read_notifications(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "notifications", d);
    r.boolean("enabled", c.notifications.enabled);
    r.boolean("respect_focus_assist", c.notifications.respect_focus_assist);
    r.boolean("show_body", c.notifications.show_body);
    r.integer("rate_per_minute", c.notifications.rate_per_minute, 1, 120);
    r.integer("rate_per_app_per_minute", c.notifications.rate_per_app_per_minute, 1, 60);
    if (const toml::Value* arr = r.tables("apps")) {
        std::vector<NotifyApp> apps;
        std::set<std::string> seen;
        bool good = true;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "notifications.apps[" + std::to_string(i) + "]";
            const size_t mark = d.size();
            Reader ar(arr->a[i], p, d);
            Opt<std::string> b, m;
            ar.string("bundle", b, 256);
            ar.choice("mode", m, {"default", "mute", "silent"});
            ar.finish();
            if (errors_since(d, mark)) { good = false; continue; }
            if (!b || !m) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "needs bundle and mode, e.g. { bundle = \"com.apple.mail\", mode = \"silent\" }"}); good = false; continue; }
            if (!bundle_id_ok(*b)) { d.push_back({Diag::Sev::Error, arr->a[i].get("bundle")->pos, p + ".bundle", "\"" + *b + "\" is not a bundle id"}); good = false; continue; }
            if (!seen.insert(*b).second) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "\"" + *b + "\" has two rules"}); good = false; continue; }
            apps.push_back({*b, *m});
        }
        if (good) c.notifications.apps = std::move(apps);
    }
    r.finish();
}

inline void read_hotkeys(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    namespace hk = wsm::runtime::hotkeys;
    Reader r(t, "hotkeys", d);
    std::vector<std::pair<std::string, std::pair<std::string, Pos>>> seen;   // chord -> (action, pos)
    for (hk::Action a : {hk::Action::ShowHide, hk::Action::Launcher, hk::Action::PauseResume, hk::Action::DesktopToggle}) {
        const std::string k = hk::action_key(a);
        auto* v = r.raw(k);
        if (!v) continue;
        if (!v->is_str()) { r.type_error(*v, k, "a string like \"Ctrl+Alt+H\" (\"\" turns it off)"); continue; }
        std::string chord = v->s;
        if (chord == "default") chord = hk::default_config().find(a)->text;
        if (!chord.empty()) {
            const std::string n = hk::normalize(chord);
            if (n.empty()) { r.error(*v, k, "\"" + v->s + "\" is not a shortcut (use for example \"Ctrl+Alt+H\"; it needs Ctrl, Alt or Win and one key)"); continue; }
            chord = n;
            for (auto& s : seen)
                if (s.first == chord) { r.error(*v, k, chord + " is already used by " + s.second.first + " (line " + std::to_string(s.second.second.line) + ")"); chord.clear(); break; }
            if (chord.empty()) continue;
            seen.push_back({chord, {k, v->pos}});
        }
        c.hotkeys.chords.push_back({k, chord});
    }
    r.finish();
}

inline void read_files(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "files", d);
    r.boolean("windows_drives", c.files.windows_drives);
    r.boolean("mac_files", c.files.mac_files);
    r.finish();
}

inline void read_network(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "network", d);
    r.choice("mode", c.network.mode, {"nat", "bridged"});
    r.string("adapter", c.network.adapter, 256);
    r.boolean("prune_forwards", c.network.prune_forwards);
    if (const toml::Value* arr = r.tables("forward")) {
        std::vector<Forward> list;
        bool good = true;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "network.forward[" + std::to_string(i) + "]";
            const size_t mark = d.size();
            Reader fr(arr->a[i], p, d);
            Opt<int> h, g; Opt<std::string> proto, bind, label;
            fr.integer("host", h, 1, 65535);
            fr.integer("guest", g, 1, 65535);
            fr.choice("proto", proto, {"tcp", "udp"});
            fr.choice("bind", bind, {"127.0.0.1", "0.0.0.0"});
            fr.string("label", label, 40);
            fr.finish();
            if (errors_since(d, mark)) { good = false; continue; }
            if (!h || !g) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "needs host (the PC port) and guest (the Mac port)"}); good = false; continue; }
            Forward f; f.host = *h; f.guest = *g; f.proto = proto.value_or("tcp"); f.bind = bind.value_or("127.0.0.1"); f.label = label.value_or("");
            for (auto& o : list) if (o.same_port(f)) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "PC port " + std::to_string(f.host) + "/" + f.proto + " is forwarded twice"}); good = false; }
            if (f.host < 1024) d.push_back({Diag::Sev::Warning, arr->a[i].get("host")->pos, p + ".host", "ports below 1024 may need Windows administrator rights"});
            list.push_back(f);
        }
        if (good) c.network.forwards = std::move(list);
    }
    r.finish();
    if (c.network.adapter && c.network.mode && *c.network.mode == "nat")
        d.push_back({Diag::Sev::Warning, t.get("adapter")->pos, "network.adapter", "is only used in bridged mode"});
}

inline void read_integration(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "integration", d);
    if (auto* v = r.raw("start_menu_folder")) {
        if (!v->is_str()) r.type_error(*v, "start_menu_folder", "a string");
        else {
            const std::string& s = v->s;
            bool ok = s.size() <= 80;
            for (unsigned char ch : s) if (ch < 32 || std::string("<>:\"/\\|?*").find(static_cast<char>(ch)) != std::string::npos) ok = false;
            if (!s.empty() && (s.back() == '.' || s.back() == ' ')) ok = false;
            if (!ok) r.error(*v, "start_menu_folder", "must be a folder name without < > : \" / \\ | ? * (or \"\" for the top of the Start menu)");
            else c.integration.start_menu_folder = s;
        }
    }
    r.boolean("desktop_shortcuts", c.integration.desktop_shortcuts);
    r.boolean("context_menu", c.integration.context_menu);
    r.strings("open_with", c.integration.open_with, [](const std::string& s) { return s == ".dmg" || s == ".pkg" || s == ".app"; }, "one of \".dmg\", \".pkg\", \".app\"", 3);
    r.finish();
}

inline void read_guest(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "guest", d);
    r.boolean("start_vm", c.guest.start_vm);
    r.boolean("command_line_tools", c.guest.command_line_tools);
    r.boolean("homebrew", c.guest.homebrew);
    r.strings("brew", c.guest.brew, brew_name_ok, "a Homebrew formula name", 300);
    if (c.guest.brew && !c.guest.brew->empty() && c.guest.homebrew && !*c.guest.homebrew)
        d.push_back({Diag::Sev::Error, t.get("brew")->pos, "guest.brew", "needs Homebrew; remove homebrew = false or the formula list"});
    if (const toml::Value* arr = r.tables("defaults")) {
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "guest.defaults[" + std::to_string(i) + "]";
            const toml::Value& e = arr->a[i];
            const size_t mark = d.size();
            Reader dr(e, p, d);
            DefaultsEntry x; x.pos = e.pos;
            Opt<std::string> dom, key, type; Opt<bool> ch;
            dr.string("domain", dom, 200);
            dr.string("key", key, 200);
            dr.choice("type", type, {"bool", "int", "float", "string"});
            dr.boolean("current_host", ch);
            const toml::Value* val = dr.raw("value");
            dr.finish();
            if (errors_since(d, mark)) continue;
            if (!dom || !key || !val) { d.push_back({Diag::Sev::Error, e.pos, p, "needs domain, key and value, e.g. { domain = \"com.apple.dock\", key = \"autohide\", value = true }"}); continue; }
            if (!defaults_word_ok(*dom) || dom->front() == '-') { d.push_back({Diag::Sev::Error, e.get("domain")->pos, p + ".domain", "may contain only letters, digits, '.', '-', '_' and spaces"}); continue; }
            if (!defaults_word_ok(*key) || key->front() == '-') { d.push_back({Diag::Sev::Error, e.get("key")->pos, p + ".key", "may contain only letters, digits, '.', '-', '_' and spaces"}); continue; }
            // The type follows the TOML value unless written; a written type must match.
            std::string inferred = val->is_bool() ? "bool" : val->is_int() ? "int" : val->is_float() ? "float" : val->is_str() ? "string" : "";
            if (inferred.empty()) { d.push_back({Diag::Sev::Error, val->pos, p + ".value", "must be true/false, a number or a string"}); continue; }
            const std::string ty = type.value_or(inferred);
            if (ty != inferred && !(ty == "float" && inferred == "int")) { d.push_back({Diag::Sev::Error, val->pos, p + ".value", "is a " + inferred + " but type is \"" + ty + "\""}); continue; }
            x.domain = *dom; x.key = *key; x.type = ty; x.current_host = ch.value_or(false);
            x.value = val->is_bool() ? (val->b ? "true" : "false") : val->is_int() ? std::to_string(val->i) : val->is_float() ? std::to_string(val->f) : val->s;
            if (val->is_str() && (val->s.size() > 4096 || val->s.find('\n') != std::string::npos)) { d.push_back({Diag::Sev::Error, val->pos, p + ".value", "must be one line of at most 4096 characters"}); continue; }
            if (detail::secret_key_name(x.key)) { d.push_back({Diag::Sev::Error, e.get("key")->pos, p + ".key", "looks like a secret; passwords and tokens never go in wsm.toml"}); continue; }
            c.guest.defaults.push_back(std::move(x));
        }
    }
    if (const toml::Value* arr = r.tables("launch_agents")) {
        std::set<std::string> labels;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "guest.launch_agents[" + std::to_string(i) + "]";
            const toml::Value& e = arr->a[i];
            const size_t mark = d.size();
            Reader lr(e, p, d);
            LaunchAgent a; a.pos = e.pos;
            Opt<std::string> label; Opt<std::vector<std::string>> prog; Opt<bool> ral, ka;
            lr.string("label", label, 120);
            lr.strings("program", prog, [](const std::string& s) { return !s.empty() && s.size() < 1024 && s.find('\n') == std::string::npos; }, "a program argument", 64);
            lr.boolean("run_at_load", ral);
            lr.boolean("keep_alive", ka);
            lr.finish();
            if (errors_since(d, mark)) continue;
            if (!label || !prog || prog->empty()) { d.push_back({Diag::Sev::Error, e.pos, p, "needs label and program, e.g. { label = \"com.me.sync\", program = [\"/usr/local/bin/sync\", \"--quiet\"] }"}); continue; }
            if (!label_ok(*label)) { d.push_back({Diag::Sev::Error, e.get("label")->pos, p + ".label", "may contain only letters, digits, '.', '-' and '_'"}); continue; }
            if (label->rfind("com.wsm.", 0) == 0 || label->rfind("com.apple.", 0) == 0) { d.push_back({Diag::Sev::Error, e.get("label")->pos, p + ".label", "com.wsm.* and com.apple.* labels are reserved"}); continue; }
            if ((*prog)[0].empty() || (*prog)[0][0] != '/') { d.push_back({Diag::Sev::Error, e.get("program")->pos, p + ".program", "the first element must be an absolute path on the Mac"}); continue; }
            if (!labels.insert(*label).second) { d.push_back({Diag::Sev::Error, e.pos, p, "label " + *label + " is used twice"}); continue; }
            a.label = *label; a.program = *prog; a.run_at_load = ral.value_or(true); a.keep_alive = ka.value_or(false);
            c.guest.launch_agents.push_back(std::move(a));
        }
    }
    if (const toml::Value* arr = r.tables("scripts")) {
        std::set<std::string> names;
        for (size_t i = 0; i < arr->a.size(); ++i) {
            const std::string p = "guest.scripts[" + std::to_string(i) + "]";
            const toml::Value& e = arr->a[i];
            const size_t mark = d.size();
            Reader sr(e, p, d);
            Script s; s.pos = e.pos;
            Opt<std::string> name, run, body;
            sr.string("name", name, 80);
            sr.choice("run", run, {"once", "always"});
            sr.string("shell", body, 64 * 1024);
            sr.finish();
            if (errors_since(d, mark)) continue;
            if (!name || !body) { d.push_back({Diag::Sev::Error, e.pos, p, "needs name and shell (the script text, usually a '''multi-line string''')"}); continue; }
            if (!label_ok(*name)) { d.push_back({Diag::Sev::Error, e.get("name")->pos, p + ".name", "may contain only letters, digits, '.', '-' and '_'"}); continue; }
            if (!names.insert(*name).second) { d.push_back({Diag::Sev::Error, e.pos, p, "two scripts are named " + *name}); continue; }
            s.name = *name; s.run = run.value_or("once"); s.body = *body;
            c.guest.scripts.push_back(std::move(s));
        }
    }
    r.finish();
}

inline void read_memory(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "memory", d);
    r.boolean("adaptive", c.memory.adaptive);
    r.integer("limit_mib", c.memory.limit_mib, 0, 4194304, " MiB");
    if (c.memory.limit_mib && *c.memory.limit_mib > 0 && *c.memory.limit_mib < 2048) {
        r.error(*t.get("limit_mib"), "limit_mib", "is below 2048 MiB: macOS needs at least 2 GB (0 = no limit)");
        c.memory.limit_mib.reset();
    }
    r.choice("release", c.memory.release, {"auto", "trim", "trim-reset", "off"});
    r.finish();
}

inline void read_shell(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "shell", d);
    r.boolean("iconic_thumbnails", c.shell.iconic_thumbnails);
    r.boolean("sharper_scaling", c.shell.sharper_scaling);
    r.boolean("full_session_shortcut", c.shell.full_session_shortcut);
    r.finish();
}

inline void read_windows(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "windows", d);
    r.choice("canvas", c.windows.canvas, {"off", "auto", "on"});
    r.choice("canvas_source", c.windows.canvas_source, {"auto", "vnc", "screendump"});
    r.finish();
}

inline void read_snapshots(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "snapshots", d);
    r.integer("keep_auto_points", c.snapshots.keep_auto_points, -1, 50);
    r.integer("reserve_gb", c.snapshots.reserve_gb, 0, 2048, " GB");
    r.boolean("before_wsm_update", c.snapshots.before_wsm_update);
    r.boolean("before_repair", c.snapshots.before_repair);
    r.boolean("safety_before_restore", c.snapshots.safety_before_restore);
    r.finish();
}

// A Windows device's friendly name as the Devices page shows it, or "default".
inline bool device_name_ok(const std::string& s) {
    if (s.empty() || s.size() > 200) return false;
    for (unsigned char ch : s) if (ch < 32) return false;
    return true;
}
// A USB device key as `wsm usb devices` prints it: vvvv:pppp, vvvv:pppp/<serial> or vvvv:pppp@<port>.
inline bool usb_key_ok(const std::string& s) {
    if (s.size() < 9 || s.size() > 160 || s[4] != ':') return false;
    for (size_t i = 0; i < 9; ++i) if (i != 4 && !std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
    if (s.size() == 9) return true;
    if ((s[9] != '/' && s[9] != '@') || s.size() == 10) return false;
    for (unsigned char ch : s) if (ch < 32 || ch == '"' || ch == '\\') return false;
    return true;
}

inline void read_devices(const toml::Value& t, Config& c, std::vector<Diag>& d) {
    Reader r(t, "devices", d);
    auto& dv = c.devices;
    r.boolean("bus", dv.bus);
    r.boolean("wifi_status", dv.wifi_status);
    auto name = [&](Reader& rr, const char* k, Opt<std::string>& out, bool allow_off) {
        auto* v = rr.raw(k);
        if (!v) return;
        if (!v->is_str()) { rr.type_error(*v, k, "a string"); return; }
        if (!device_name_ok(v->s)) { rr.error(*v, k, "must be a device name as the Devices page shows it, or \"default\""); return; }
        if (!allow_off && v->s == "off") { rr.error(*v, k, "cannot be \"off\"; set enabled = false instead"); return; }
        out = v->s;
    };
    if (const toml::Value* a = r.table("audio")) {
        Reader ar(*a, "devices.audio", d);
        ar.boolean("enabled", dv.audio_enabled);
        name(ar, "output", dv.audio_output, false);
        name(ar, "input", dv.audio_input, true);
        ar.finish();
    }
    if (const toml::Value* cam = r.table("camera")) {
        Reader cr(*cam, "devices.camera", d);
        cr.choice("mode", dv.camera_mode, {"off", "uvc", "extension"});
        name(cr, "device", dv.camera_device, false);
        cr.choice("transfer", dv.camera_transfer, {"iso", "bulk"});
        cr.finish();
        if (dv.camera_transfer && dv.camera_mode && *dv.camera_mode != "uvc")
            d.push_back({Diag::Sev::Warning, cam->get("transfer")->pos, "devices.camera.transfer", "is only used when mode = \"uvc\""});
    }
    if (const toml::Value* in = r.table("input")) {
        Reader ir(*in, "devices.input", d);
        ir.boolean("enabled", dv.input_enabled);
        if (const toml::Value* arr = ir.tables("rules")) {
            std::vector<InputRuleEntry> list;
            bool good = arr->a.size() <= 64;
            if (!good) d.push_back({Diag::Sev::Error, arr->pos, "devices.input.rules", "has more than 64 entries"});
            for (size_t i = 0; good && i < arr->a.size(); ++i) {
                const std::string p = "devices.input.rules[" + std::to_string(i) + "]";
                const size_t mark = d.size();
                Reader er(arr->a[i], p, d);
                Opt<std::string> m, f;
                er.string("match", m, 200);
                er.choice("forward", f, {"off", "focused", "always"});
                er.finish();
                if (errors_since(d, mark)) { good = false; continue; }
                if (!m || !f) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "needs match (keyboard, mouse, gamepad, *, vvvv:pppp, xinput:0..3 or path:...) and forward (off, focused or always)"}); good = false; continue; }
                if (!wsm::devices::input::valid_match(*m)) { d.push_back({Diag::Sev::Error, arr->a[i].get("match")->pos, p + ".match", "\"" + *m + "\" is not keyboard, mouse, gamepad, *, vvvv:pppp, xinput:0..3 or path:..."}); good = false; continue; }
                list.push_back({*m, *f});
            }
            if (good) dv.input_rules = std::move(list);
        }
        ir.finish();
        if (dv.input_rules && !dv.input_rules->empty() && dv.input_enabled && !*dv.input_enabled)
            d.push_back({Diag::Sev::Warning, in->get("rules")->pos, "devices.input.rules", "are kept but not used while devices.input.enabled = false"});
    }
    if (const toml::Value* u = r.table("usb")) {
        Reader ur(*u, "devices.usb", d);
        if (const toml::Value* arr = ur.tables("remember")) {
            std::vector<UsbRemember> list;
            bool good = true;
            for (size_t i = 0; i < arr->a.size(); ++i) {
                const std::string p = "devices.usb.remember[" + std::to_string(i) + "]";
                const size_t mark = d.size();
                Reader er(arr->a[i], p, d);
                Opt<std::string> dev, ch;
                er.string("device", dev, 160);
                er.choice("choice", ch, {"ask", "mac", "windows"});
                er.finish();
                if (errors_since(d, mark)) { good = false; continue; }
                if (!dev || !ch) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, "needs device (as `wsm usb devices` shows it) and choice (ask, mac or windows)"}); good = false; continue; }
                if (!usb_key_ok(*dev)) { d.push_back({Diag::Sev::Error, arr->a[i].get("device")->pos, p + ".device", "must look like 0a12:0001, 0a12:0001/<serial> or 0a12:0001@<port> (see `wsm usb devices`)"}); good = false; continue; }
                std::string key = *dev;
                for (size_t k = 0; k < 9; ++k) key[k] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[k])));
                bool dup = false;
                for (auto& o : list) if (o.device == key) dup = true;
                if (dup) { d.push_back({Diag::Sev::Error, arr->a[i].pos, p, key + " is listed twice"}); good = false; continue; }
                list.push_back({key, *ch});
            }
            if (good) dv.usb_remember = std::move(list);
        }
        ur.finish();
    }
    r.finish();
}

// Values that look secret, anywhere in the file (keys are checked by Reader::finish and here).
inline void scan_secrets(const toml::Value& v, const std::string& path, std::vector<Diag>& d) {
    if (v.is_str() && secret_value(v.s)) d.push_back({Diag::Sev::Error, v.pos, path, "contains a private key; secrets never go in wsm.toml"});
    if (v.is_arr()) for (size_t i = 0; i < v.a.size(); ++i) scan_secrets(v.a[i], path + "[" + std::to_string(i) + "]", d);
    if (v.is_tab()) for (auto& kv : v.tab) scan_secrets(kv.second, path.empty() ? kv.first : path + "." + kv.first, d);
}

}  // namespace detail

// Converts a parsed (and already layered) document. Errors and warnings go to `d`; the returned model holds
// everything that was valid.
inline Config from_toml(const toml::Value& root, std::vector<Diag>& d) {
    Config c;
    Reader r(root, "", d);
    if (auto* v = r.raw("schema_version")) {
        if (!v->is_int()) r.type_error(*v, "schema_version", "a whole number");
        else if (v->i > kSchemaVersion) r.error(*v, "schema_version", "is " + std::to_string(v->i) + ", but this WSM reads version " + std::to_string(kSchemaVersion) + "; update WSM");
        else if (v->i < 1) r.error(*v, "schema_version", "must be 1");
        else c.schema_version = static_cast<int>(v->i);
    } else {
        d.push_back({Diag::Sev::Warning, root.pos, "schema_version", "is missing; assuming schema_version = 1 (write it on the first line)"});
    }
    r.raw("include");   // handled by load(); never reaches here after layering, but a lone file may still have it
    struct Section { const char* name; void (*fn)(const toml::Value&, Config&, std::vector<Diag>&); };
    static const Section sections[] = {
        {"vm", detail::read_vm}, {"resources", detail::read_resources}, {"apps", detail::read_apps}, {"links", detail::read_links},
        {"notifications", detail::read_notifications}, {"hotkeys", detail::read_hotkeys}, {"files", detail::read_files},
        {"network", detail::read_network}, {"integration", detail::read_integration}, {"guest", detail::read_guest},
        {"shell", detail::read_shell}, {"windows", detail::read_windows}, {"snapshots", detail::read_snapshots}, {"devices", detail::read_devices},
        {"memory", detail::read_memory},
    };
    for (auto& s : sections) if (const toml::Value* t = r.table(s.name)) s.fn(*t, c, d);
    r.finish();
    detail::scan_secrets(root, "", d);
    // Cross-section rules.
    if (c.resources.profiles_enabled && *c.resources.profiles_enabled && (c.vm.cpus || c.vm.memory_mib)) {
        const toml::Value* vm = root.get("vm");
        d.push_back({Diag::Sev::Error, vm ? vm->pos : root.pos, "vm.cpus",
                     "vm.cpus and vm.memory_mib cannot be set while resources.profiles.enabled = true; the profiles' lean and desktop sizes are used instead"});
    }
    if (c.vm.cpus.has_value() != c.vm.memory_mib.has_value()) {
        const toml::Value* vm = root.get("vm");
        d.push_back({Diag::Sev::Error, vm ? vm->pos : root.pos, c.vm.cpus ? "vm.memory_mib" : "vm.cpus", "set vm.cpus and vm.memory_mib together (WSM changes them in one step)"});
    }
    if (c.vm.audio_input.value_or(false) && c.devices.audio_enabled.value_or(false) && c.devices.audio_input.value_or("default") != "off") {
        const toml::Value* dv = root.get("devices");
        d.push_back({Diag::Sev::Warning, dv ? dv->pos : root.pos, "devices.audio.input",
                     "the Mac gets two microphones (vm.audio_input's virtio-sound one and WSM Microphone); set vm.audio_input = false or devices.audio.input = \"off\""});
    }
    return c;
}

// Every key path the model reads (arrays as name[]): the JSON schema and docs are tested against this list.
inline std::vector<std::string> known_keys() {
    return {
        "schema_version", "include.files", "include.required",
        "vm.cpus", "vm.memory_mib", "vm.gpu", "vm.auto_start", "vm.idle_shutdown", "vm.audio_input", "vm.display.ui_scale",
        "vm.display.extra.mode", "vm.display.extra.count", "vm.display.extra.main_monitor", "vm.display.extra.monitor_1", "vm.display.extra.monitor_2",
        "vm.display.extra.size_1", "vm.display.extra.size_2",
        "resources.host_usage", "resources.profiles.enabled", "resources.profiles.lean.cpus", "resources.profiles.lean.memory_mib",
        "resources.profiles.desktop.cpus", "resources.profiles.desktop.memory_mib",
        "apps.update_policy", "apps.update_check", "apps.update_time", "apps.start_vm_for_updates", "apps.remove_unlisted",
        "apps.install[].id", "apps.install[].source", "apps.install[].version", "apps.install[].update",
        "links.mac_to_windows", "links.default", "links.ask_first", "links.rules[].match", "links.rules[].target",
        "notifications.enabled", "notifications.respect_focus_assist", "notifications.show_body", "notifications.rate_per_minute",
        "notifications.rate_per_app_per_minute", "notifications.apps[].bundle", "notifications.apps[].mode",
        "hotkeys.show-hide", "hotkeys.launcher", "hotkeys.pause-resume", "hotkeys.desktop",
        "files.windows_drives", "files.mac_files",
        "network.mode", "network.adapter", "network.prune_forwards", "network.forward[].host", "network.forward[].guest",
        "network.forward[].proto", "network.forward[].bind", "network.forward[].label",
        "integration.start_menu_folder", "integration.desktop_shortcuts", "integration.context_menu", "integration.open_with",
        "guest.start_vm", "guest.command_line_tools", "guest.homebrew", "guest.brew",
        "guest.defaults[].domain", "guest.defaults[].key", "guest.defaults[].type", "guest.defaults[].value", "guest.defaults[].current_host",
        "guest.launch_agents[].label", "guest.launch_agents[].program", "guest.launch_agents[].run_at_load", "guest.launch_agents[].keep_alive",
        "guest.scripts[].name", "guest.scripts[].run", "guest.scripts[].shell",
        "shell.iconic_thumbnails", "shell.sharper_scaling", "shell.full_session_shortcut",
        "windows.canvas", "windows.canvas_source",
        "snapshots.keep_auto_points", "snapshots.reserve_gb", "snapshots.before_wsm_update", "snapshots.before_repair", "snapshots.safety_before_restore",
        "devices.bus", "devices.wifi_status", "devices.audio.enabled", "devices.audio.output", "devices.audio.input",
        "devices.camera.mode", "devices.camera.device", "devices.camera.transfer", "devices.input.enabled",
        "devices.input.rules[].match", "devices.input.rules[].forward", "devices.usb.remember[].device", "devices.usb.remember[].choice",
        "memory.adaptive", "memory.limit_mib", "memory.release",
    };
}

// ---------------------------------------------------------------- loading with [include] layering

struct SourceFile { std::string path; std::string text; };

// Reads a file: `path` as written in [include] (already joined with the including file's folder by load()).
// Returns false with `err` set when it can't be read.
using Loader = std::function<bool(const std::string& path, std::string& text, std::string& err)>;

struct Loaded {
    Config config;
    toml::Value merged;                // the layered document (include removed)
    std::vector<SourceFile> files;     // index = Pos::src; [0] is the file given to load()
    std::vector<Diag> diags;
    bool ok() const { for (auto& d : diags) if (d.sev == Diag::Sev::Error) return false; return true; }
};

namespace detail {

inline std::string dir_of(const std::string& p) {
    const auto cut = p.find_last_of("\\/");
    return cut == std::string::npos ? std::string() : p.substr(0, cut + 1);
}
inline bool is_absolute(const std::string& p) {
    return (p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) ||
           p.rfind("\\\\", 0) == 0 || (!p.empty() && p[0] == '/');
}
// %NAME% environment references (Windows style), e.g. %ProgramData%\WSM\wsm.toml.
inline bool expand_env(const std::string& in, const std::function<std::string(const std::string&)>& getenv_fn, std::string& out, std::string& err) {
    out.clear();
    for (size_t i = 0; i < in.size();) {
        if (in[i] != '%') { out.push_back(in[i++]); continue; }
        const size_t e = in.find('%', i + 1);
        if (e == std::string::npos) { err = "unmatched '%' in \"" + in + "\""; return false; }
        const std::string name = in.substr(i + 1, e - i - 1);
        const std::string val = getenv_fn ? getenv_fn(name) : std::string();
        if (name.empty() || val.empty()) { err = "%" + name + "% is not set"; return false; }
        out += val; i = e + 1;
    }
    return true;
}

// Layering: tables merge key by key, anything else (values, arrays, arrays of tables) is replaced by the upper file.
inline void merge_into(toml::Value& base, const toml::Value& upper) {
    for (auto& kv : upper.tab) {
        toml::Value* b = base.get(kv.first);
        if (b && b->is_tab() && kv.second.is_tab()) merge_into(*b, kv.second);
        else if (b) *b = kv.second;
        else base.tab.push_back(kv);
    }
}

inline bool load_rec(const std::string& path, const Loader& loader, const std::function<std::string(const std::string&)>& getenv_fn,
                     Loaded& L, std::vector<std::string>& stack, toml::Value& out, Pos from, int depth) {
    std::string text, err;
    if (!loader(path, text, err)) { L.diags.push_back({Diag::Sev::Error, from, "include.files", "cannot read " + path + ": " + err}); return false; }
    const int src = static_cast<int>(L.files.size());
    L.files.push_back({path, text});
    toml::Value doc; toml::ParseError pe;
    if (!toml::parse(text, doc, pe, src)) { L.diags.push_back({Diag::Sev::Error, pe.pos, "", pe.message}); return false; }
    toml::Value layered; layered.t = toml::Value::T::Tab; layered.pos = doc.pos;
    if (const toml::Value* inc = doc.get("include")) {
        if (!inc->is_tab()) { L.diags.push_back({Diag::Sev::Error, inc->pos, "include", "must be a table: [include] files = [\"...\"]"}); return false; }
        Reader ir(*inc, "include", L.diags);
        Opt<std::vector<std::string>> files; Opt<bool> required;
        ir.strings("files", files, [](const std::string& s) { return !s.empty() && s.size() < 1024; }, "a file path", 16);
        ir.boolean("required", required);
        ir.finish();
        if (files) for (size_t i = 0; i < files->size(); ++i) {
            const toml::Value& fv = inc->get("files")->a[i];
            std::string p, e;
            if (!expand_env((*files)[i], getenv_fn, p, e)) {
                L.diags.push_back({required.value_or(true) ? Diag::Sev::Error : Diag::Sev::Warning, fv.pos, "include.files[" + std::to_string(i) + "]", e});
                continue;
            }
            if (!is_absolute(p)) p = dir_of(path) + p;
            if (std::find(stack.begin(), stack.end(), p) != stack.end()) { L.diags.push_back({Diag::Sev::Error, fv.pos, "include.files", p + " includes itself (directly or through another file)"}); continue; }
            if (depth >= 4) { L.diags.push_back({Diag::Sev::Error, fv.pos, "include.files", "includes are nested more than 4 deep"}); continue; }
            std::string probe, perr;
            if (!required.value_or(true) && !loader(p, probe, perr)) {
                L.diags.push_back({Diag::Sev::Warning, fv.pos, "include.files[" + std::to_string(i) + "]", "skipped: " + p + " (" + perr + ")"});
                continue;
            }
            stack.push_back(p);
            toml::Value sub;
            if (load_rec(p, loader, getenv_fn, L, stack, sub, fv.pos, depth + 1)) merge_into(layered, sub);
            stack.pop_back();
        }
    }
    toml::Value own = doc;
    own.tab.erase(std::remove_if(own.tab.begin(), own.tab.end(), [](auto& kv) { return kv.first == "include"; }), own.tab.end());
    merge_into(layered, own);
    out = std::move(layered);
    return true;
}

}  // namespace detail

// Loads `path` (and its includes, lowest layer first), validates the result. `getenv_fn` expands %NAME%.
inline Loaded load(const std::string& path, const Loader& loader, const std::function<std::string(const std::string&)>& getenv_fn = {}) {
    Loaded L;
    std::vector<std::string> stack{path};
    toml::Value merged;
    if (detail::load_rec(path, loader, getenv_fn, L, stack, merged, Pos{1, 1, 0}, 0)) {
        L.merged = merged;
        L.config = from_toml(L.merged, L.diags);
    }
    std::stable_sort(L.diags.begin(), L.diags.end(), [](const Diag& a, const Diag& b) {
        if (a.pos.src != b.pos.src) return a.pos.src < b.pos.src;
        if (a.pos.line != b.pos.line) return a.pos.line < b.pos.line;
        return a.pos.col < b.pos.col;
    });
    return L;
}

// Text without a file on disk (the Manager's editor): includes are still read through `loader`, relative to `base_path`.
inline Loaded load_text(const std::string& text, const std::string& base_path, const Loader& loader,
                        const std::function<std::string(const std::string&)>& getenv_fn = {}) {
    const std::string self = base_path.empty() ? std::string("wsm.toml") : base_path;
    Loader l = [&](const std::string& p, std::string& out, std::string& err) {
        if (p == self) { out = text; return true; }
        return loader ? loader(p, out, err) : (err = "includes are not available here", false);
    };
    return load(self, l, getenv_fn);
}

// "wsm.toml:12:5: error: vm.cpus: must be between 2 and 64 (got 99)"
inline std::string format_diag(const Loaded& L, const Diag& d) {
    const std::string file = d.pos.src >= 0 && static_cast<size_t>(d.pos.src) < L.files.size() ? L.files[d.pos.src].path : std::string("wsm.toml");
    std::string o = file + ":" + std::to_string(d.pos.line) + ":" + std::to_string(d.pos.col) + ": " + (d.sev == Diag::Sev::Error ? "error" : "warning") + ": ";
    if (!d.path.empty()) o += d.path + ": ";
    return o + d.message;
}

}  // namespace wsm::wsmfile
