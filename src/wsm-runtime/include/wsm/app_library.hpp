#pragma once
// The app library (docs/app-library.md): where each installed Mac app came from, its update policy and history, the
// Start menu folder that lists every app, Explorer's "Add to WSM", and the updater's schedule. Pure: no OS calls (the
// Windows side is src/app_library_service.cpp; tests/wsm_app_library_tests.cpp runs this on Linux).
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/wsmfile/model.hpp"

namespace wsm::library {

namespace mj = wsm::runtime::mj;

// ---------------------------------------------------------------- settings

struct Settings {                       // POST /api/library/settings, wsm.toml [apps]
    std::string update_policy = "ask";  // auto | ask | off: for apps without their own
    std::string update_check = "daily"; // daily | weekly | off
    std::string update_time;            // "" (whenever the Mac runs) or "HH:MM" local time
    bool start_vm = false;              // the updater may start macOS (only at update_time)
};

struct Integration {                            // GET/POST /api/settings/integration, wsm.toml [integration]
    std::string start_menu_folder = "Mac Apps";  // "" = the top of the Start menu
    bool desktop_shortcuts = true;               // a Desktop icon for each newly installed app
    bool context_menu = true;                    // "Add to WSM" on .dmg/.pkg/.mpkg files and .app folders
    std::vector<std::string> open_with = {".dmg", ".pkg", ".app"};   // double-click opens with WSM
};

struct HistoryEntry {
    int64_t at_ms = 0;
    std::string action;   // update | rollback | install
    std::string from, to, result, message;
};

struct AppMeta {
    std::string source;   // cask:..., mas:..., sparkle:..., url:..., file:..., builtin:..., "" unknown
    std::string policy;   // "" = Settings::update_policy
    std::string pin;      // never past this version
    std::string latest;   // from the last check
    std::string update;   // yes | no | unknown (last check)
    std::string reason;
    std::string sha;      // url: sha256 of the last download
    std::string team;
    std::string notified; // the version a "ready to update" toast was shown for
    int64_t checked_ms = 0;
    std::vector<HistoryEntry> history;   // newest last, at most 20
};

struct InspectItem { std::string kind, id, name, version, path, icon; };
struct InspectResult {
    std::string sha256, kind;
    std::vector<InspectItem> items;
    int64_t at_ms = 0;
};

struct Store {
    Settings settings;
    Integration integration;
    std::map<std::string, AppMeta> apps;   // by bundle id
    std::vector<InspectResult> inspected;  // "Open with WSM" results by file checksum: a file seen before needs no Mac
    int64_t last_check_ms = 0;
    std::string shortcut_folder_made;      // the folder the reconciler last filled (to clean up after a rename)
};

// ---------------------------------------------------------------- validation (same rules as wsm.toml)

inline bool folder_name_ok(const std::string& s) {
    if (s.size() > 80 || s == "." || s == "..") return false;
    for (unsigned char ch : s) if (ch < 32 || std::string("<>:\"/\\|?*").find(static_cast<char>(ch)) != std::string::npos) return false;
    return s.empty() || (s.back() != '.' && s.back() != ' ' && s.front() != ' ');
}
inline bool policy_ok(const std::string& p) { return p == "auto" || p == "ask" || p == "off"; }
inline bool time_ok(const std::string& t) {
    if (t.empty()) return true;
    if (t.size() != 5 || t[2] != ':' || !isdigit(static_cast<unsigned char>(t[0])) || !isdigit(static_cast<unsigned char>(t[1])) ||
        !isdigit(static_cast<unsigned char>(t[3])) || !isdigit(static_cast<unsigned char>(t[4]))) return false;
    return std::stoi(t.substr(0, 2)) < 24 && std::stoi(t.substr(3, 2)) < 60;
}
inline int time_minutes(const std::string& t) { return time_ok(t) && !t.empty() ? std::stoi(t.substr(0, 2)) * 60 + std::stoi(t.substr(3, 2)) : -1; }
inline bool bundle_id_ok(const std::string& id) {
    if (id.empty() || id.size() > 200 || id[0] == '-' || id[0] == '.') return false;
    for (unsigned char c : id) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_')) return false;
    return true;
}
inline bool version_ok(const std::string& v) {
    if (v.size() > 40) return false;
    for (unsigned char c : v) if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '+')) return false;
    return true;
}

// Applies a partial JSON object; nothing changes when any field is wrong.
inline bool patch_settings(const mj::Value& v, Settings& s, std::string& err) {
    if (!v.is_obj()) { err = "the body must be a JSON object"; return false; }
    Settings n = s;
    for (auto& kv : v.o) {
        const std::string& k = kv.first; const mj::Value& x = kv.second;
        if (k == "update_policy" && x.is_str() && policy_ok(x.s)) n.update_policy = x.s;
        else if (k == "update_check" && x.is_str() && (x.s == "daily" || x.s == "weekly" || x.s == "off")) n.update_check = x.s;
        else if (k == "update_time" && x.is_str() && time_ok(x.s)) n.update_time = x.s;
        else if (k == "start_vm" && x.t == mj::Value::T::Bool) n.start_vm = x.b;
        else { err = "bad value for " + k; return false; }
    }
    s = n;
    return true;
}
inline bool patch_integration(const mj::Value& v, Integration& s, std::string& err) {
    if (!v.is_obj()) { err = "the body must be a JSON object"; return false; }
    Integration n = s;
    for (auto& kv : v.o) {
        const std::string& k = kv.first; const mj::Value& x = kv.second;
        if (k == "start_menu_folder" && x.is_str() && folder_name_ok(x.s)) n.start_menu_folder = x.s;
        else if (k == "desktop_shortcuts" && x.t == mj::Value::T::Bool) n.desktop_shortcuts = x.b;
        else if (k == "context_menu" && x.t == mj::Value::T::Bool) n.context_menu = x.b;
        else if (k == "open_with" && x.is_arr()) {
            std::vector<std::string> ow;
            for (auto& e : x.a) {
                if (!e.is_str() || (e.s != ".dmg" && e.s != ".pkg" && e.s != ".app")) { err = "open_with takes \".dmg\", \".pkg\" and \".app\""; return false; }
                if (std::find(ow.begin(), ow.end(), e.s) == ow.end()) ow.push_back(e.s);
            }
            n.open_with = ow;
        } else { err = "bad value for " + k; return false; }
    }
    s = n;
    return true;
}

// ---------------------------------------------------------------- versions

// Like the guest's vercmp (wsm-lib-common.sh): numeric runs compare as numbers, "1.0" > "1.0b1". -1, 0, 1.
inline int vercmp(const std::string& a, const std::string& b) {
    auto parts = [](const std::string& s) {
        std::vector<std::string> out; std::string t;
        auto num = [](const std::string& x) { return !x.empty() && std::all_of(x.begin(), x.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }); };
        for (char c : s) {
            const bool d = std::isdigit(static_cast<unsigned char>(c)), l = std::isalpha(static_cast<unsigned char>(c));
            if (d) { if (!t.empty() && !num(t)) { out.push_back(t); t.clear(); } t += c; }
            else if (l) { if (!t.empty() && num(t)) { out.push_back(t); t.clear(); } t += c; }
            else { if (!t.empty()) out.push_back(t); t.clear(); }
        }
        if (!t.empty()) out.push_back(t);
        return out;
    };
    auto num = [](const std::string& x) { return !x.empty() && std::all_of(x.begin(), x.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }); };
    const auto A = parts(a), B = parts(b);
    for (size_t i = 0; i < std::max(A.size(), B.size()); ++i) {
        const std::string x = i < A.size() ? A[i] : "0", y = i < B.size() ? B[i] : "0";
        if (num(x) && num(y)) {
            const std::string xs = x.substr(std::min(x.find_first_not_of('0'), x.size() - 1)), ys = y.substr(std::min(y.find_first_not_of('0'), y.size() - 1));
            if (xs.size() != ys.size()) return xs.size() < ys.size() ? -1 : 1;
            if (xs != ys) return xs < ys ? -1 : 1;
        } else if (num(x)) return 1;
        else if (num(y)) return -1;
        else if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

inline std::string effective_policy(const AppMeta& m, const Settings& s) { return m.policy.empty() ? s.update_policy : m.policy; }
inline bool updatable_source(const std::string& src) {
    return src.rfind("cask:", 0) == 0 || src.rfind("mas:", 0) == 0 || src.rfind("sparkle:", 0) == 0 || src.rfind("url:", 0) == 0;
}

// ---------------------------------------------------------------- the updater's schedule

enum class Due { No, Check, CheckStartingMac };

// Checks run at most daily/weekly. With update_time, not before that time of day; without it, whenever macOS runs.
// macOS is started for it only when start_vm is set, at update_time, and only within the hour after it.
inline Due update_due(const Store& st, int64_t now_ms, int local_minutes, bool mac_running) {
    const Settings& s = st.settings;
    if (s.update_check == "off") return Due::No;
    const int64_t interval = (s.update_check == "weekly" ? 7 : 1) * 24LL * 3600 * 1000;
    const int64_t slack = 3600LL * 1000;   // a check an hour early still counts (yesterday's ran a bit late)
    if (st.last_check_ms > 0 && now_ms - st.last_check_ms < interval - slack) return Due::No;
    const int at = time_minutes(s.update_time);
    if (at >= 0 && local_minutes < at) return Due::No;
    if (mac_running) return Due::Check;
    if (s.start_vm && at >= 0 && local_minutes < at + 60) return Due::CheckStartingMac;
    return Due::No;   // waits until macOS runs
}

// ---------------------------------------------------------------- guest output

struct UpdateOut {
    std::string current, current_build, latest, latest_build, update = "unknown", reason, download, sha, backup, result, message;
    std::vector<std::string> stages;
};
inline UpdateOut parse_update(const std::string& text) {
    UpdateOut u;
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
        std::string line = text.substr(p, e - p); p = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto two = [&](std::string& a, std::string& b) {
            const auto r = line.substr(line.find(' ') + 1); const auto sp = r.rfind(' ');
            a = sp == std::string::npos ? r : r.substr(0, sp); b = sp == std::string::npos ? "" : r.substr(sp + 1);
            if (a == "-") a.clear();
            if (b == "-") b.clear();
        };
        auto rest = [&](size_t n) { return line.size() > n ? line.substr(n) : std::string(); };
        if (line.rfind("CURRENT ", 0) == 0) two(u.current, u.current_build);
        else if (line.rfind("LATEST ", 0) == 0) two(u.latest, u.latest_build);
        else if (line.rfind("UPDATE ", 0) == 0) u.update = rest(7);
        else if (line.rfind("REASON ", 0) == 0) u.reason = rest(7);
        else if (line.rfind("DOWNLOAD ", 0) == 0) u.download = rest(9);
        else if (line.rfind("SHA256 ", 0) == 0) u.sha = rest(7);
        else if (line.rfind("BACKUP ", 0) == 0) u.backup = rest(7);
        else if (line.rfind("STAGE ", 0) == 0) u.stages.push_back(rest(6));
        else if (line.rfind("RESULT ", 0) == 0) {
            const auto r = rest(7); const auto sp = r.find(' ');
            u.result = r.substr(0, sp); u.message = sp == std::string::npos ? "" : r.substr(sp + 1);
        }
    }
    return u;
}

inline InspectResult parse_inspect(const std::string& text) {
    InspectResult r;
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
        std::string line = text.substr(p, e - p); p = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("SHA256 ", 0) == 0) r.sha256 = line.substr(7);
        else if (line.rfind("KIND ", 0) == 0) r.kind = line.substr(5);
        else if (line.rfind("ITEM\t", 0) == 0) {
            std::vector<std::string> f; size_t q = 5;
            while (true) { size_t t = line.find('\t', q); f.push_back(line.substr(q, t == std::string::npos ? std::string::npos : t - q)); if (t == std::string::npos) break; q = t + 1; }
            if (f.size() < 6) continue;
            for (auto& x : f) if (x == "-") x.clear();
            r.items.push_back({f[0], f[1], f[2], f[3], f[4], f[5]});
        }
    }
    return r;
}

struct MetaOut { std::string path, id, name, version, build, min_macos, feed, team, source; };
inline std::vector<MetaOut> parse_meta(const std::string& text) {
    std::vector<MetaOut> out;
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
        const std::string line = text.substr(p, e - p); p = e + 1;
        mj::Value v;
        if (!mj::parse(line, v) || !v.is_obj()) continue;
        out.push_back({v.str("path"), v.str("id"), v.str("name"), v.str("version"), v.str("build"), v.str("min_macos"), v.str("feed"), v.str("team"), v.str("source")});
    }
    return out;
}

// ---------------------------------------------------------------- "Open with WSM": the confirmation

struct Installed { std::string id, version; };
struct ConfirmView {
    std::string heading;              // "Install Example?" / "Install 2 apps from Tools.dmg?"
    std::vector<std::string> lines;   // one per item: "Example 1.2", "Example 1.2 (replaces 1.1)", "Tools (installer package)"
    std::string icon;                 // the first app's icon (PNG on Windows), "" for none
    bool already = false;             // every app in it is installed at this version: "Open" is offered first
    std::string open_id;              // the app "Open" starts
    bool runs_package = false;        // a .pkg runs Apple's installer (it may need the Mac password set up for sudo)
};
inline ConfirmView confirm_view(const InspectResult& r, const std::vector<Installed>& have, const std::string& file_name) {
    ConfirmView v;
    int apps = 0, same = 0;
    for (auto& it : r.items) {
        std::string line = it.name.empty() ? (it.id.empty() ? it.path : it.id) : it.name;
        if (!it.version.empty()) line += " " + it.version;
        if (it.kind == "pkg") { v.runs_package = true; line += " (installer package)"; v.lines.push_back(line); continue; }
        ++apps;
        if (v.icon.empty()) v.icon = it.icon;
        const Installed* cur = nullptr;
        for (auto& h : have) if (!it.id.empty() && h.id == it.id) cur = &h;
        if (cur && vercmp(cur->version, it.version) == 0) { ++same; line += " (installed)"; if (v.open_id.empty()) v.open_id = it.id; }
        else if (cur) line += vercmp(it.version, cur->version) > 0 ? " (updates " + cur->version + ")" : " (replaces " + cur->version + ")";
        v.lines.push_back(line);
    }
    v.already = apps > 0 && same == apps && !v.runs_package;
    if (!v.already) v.open_id.clear();
    if (r.items.size() == 1) {
        const auto& it = r.items[0];
        const std::string name = it.name.empty() ? file_name : it.name;
        v.heading = v.already ? name + " is already installed" : "Install " + name + "?";
    } else {
        v.heading = v.already ? "Everything in " + file_name + " is already installed"
                              : "Install " + std::to_string(r.items.size()) + " items from " + file_name + "?";
    }
    return v;
}

// ---------------------------------------------------------------- the Start menu folder

// One installed app as the shortcuts show it.
struct ShortcutApp { std::string id, name, icon; };
// A shortcut file WSM made (it runs wsmlaunch.exe "<bundle id>"); others are never listed or touched.
struct OurLink { std::string where; std::string file; std::string id; std::string icon; std::string description; };  // where: folder | top | desktop | old:<name>
struct LinkAction { std::string op, where, file, id, name, icon; };   // op: create | update | remove | remove-folder

// Windows file name for an app's shortcut: no characters Windows refuses, at most 80 characters.
inline std::string shortcut_file(const std::string& name) {
    std::string o;
    for (unsigned char c : name) o += (c < 32 || std::string("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string::npos) ? '_' : static_cast<char>(c);
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && o.front() == ' ') o.erase(0, 1);
    if (o.size() > 80) o.resize(80);
    if (o.empty()) o = "Mac app";
    return o + ".lnk";
}

// What makes the Start menu match the library: one shortcut per app in the folder (named after the app; two apps with
// one name get "(bundle id)"), stale ones removed, the old top-level entries and an old folder moved away, Desktop
// icons of removed apps deleted (and all of them when desktop_shortcuts is off). Missing Desktop icons are not
// re-created: people delete those on purpose.
inline std::vector<LinkAction> plan_shortcuts(const std::vector<ShortcutApp>& apps, const Integration& in, const std::vector<OurLink>& have) {
    std::vector<LinkAction> out;
    const std::string where = in.start_menu_folder.empty() ? "top" : "folder";
    std::map<std::string, int> names;
    for (auto& a : apps) ++names[shortcut_file(a.name)];
    std::map<std::string, const ShortcutApp*> want;   // file -> app
    for (auto& a : apps) {
        std::string f = shortcut_file(a.name);
        if (names[f] > 1) f = shortcut_file(a.name + " (" + a.id + ")");
        want[f] = &a;
    }
    std::set<std::string> kept;
    for (auto& l : have) {
        if (l.where == where) {
            auto it = want.find(l.file);
            if (it != want.end() && it->second->id == l.id) {
                kept.insert(l.file);
                if (l.icon != it->second->icon || l.description != it->second->name)
                    out.push_back({"update", where, l.file, l.id, it->second->name, it->second->icon});
            } else out.push_back({"remove", where, l.file, l.id, "", ""});
        } else if (l.where == "desktop") {
            bool installed = false, off = !in.desktop_shortcuts;
            const ShortcutApp* app = nullptr;
            for (auto& a : apps) if (a.id == l.id) { installed = true; app = &a; }
            if (!installed || off) out.push_back({"remove", "desktop", l.file, l.id, "", ""});
            else if (l.icon != app->icon || l.description != app->name) out.push_back({"update", "desktop", l.file, l.id, app->name, app->icon});
        } else {
            // The top of the Start menu (WSM's first versions put apps there) or a folder from before a rename.
            out.push_back({"remove", l.where, l.file, l.id, "", ""});
        }
    }
    for (auto& [file, app] : want)
        if (!kept.count(file)) out.push_back({"create", where, file, app->id, app->name, app->icon});
    std::set<std::string> old_folders;
    for (auto& l : have) if (l.where.rfind("old:", 0) == 0) old_folders.insert(l.where);
    for (auto& f : old_folders) out.push_back({"remove-folder", f, "", "", "", ""});
    return out;
}

// ---------------------------------------------------------------- Explorer integration (HKCU only)

struct RegOp { std::string op, key, name, value; };   // op: set (REG_SZ; name "" = default) | delete-tree

// "Add to WSM" on .dmg/.pkg/.mpkg files and on .app folders; "open with WSM" for the double-click types in open_with.
// Keys WSM does not own are never written: open_with only claims an extension whose default is unset or already WSM's
// (the caller checks the current default before applying a "set" on Software\Classes\<ext>).
inline std::vector<RegOp> plan_registry(const Integration& in, const std::string& launcher) {
    std::vector<RegOp> ops;
    const std::string cmd = "\"" + launcher + "\" --install \"%1\"";
    for (const char* ext : {".dmg", ".pkg", ".mpkg"}) {
        const std::string k = std::string("Software\\Classes\\SystemFileAssociations\\") + ext + "\\shell\\WSM.AddToWsm";
        if (in.context_menu) {
            ops.push_back({"set", k, "", "Add to WSM"});
            ops.push_back({"set", k, "Icon", "\"" + launcher + "\",0"});
            ops.push_back({"set", k + "\\command", "", cmd});
        } else ops.push_back({"delete-tree", k, "", ""});
    }
    // .app bundles are folders on Windows: the verb is on folders, shown only for names ending in .app.
    const std::string dk = "Software\\Classes\\Directory\\shell\\WSM.AddToWsm";
    if (in.context_menu) {
        ops.push_back({"set", dk, "", "Add to WSM"});
        ops.push_back({"set", dk, "Icon", "\"" + launcher + "\",0"});
        ops.push_back({"set", dk, "AppliesTo", "System.ItemNameDisplay:~>\".app\""});
        ops.push_back({"set", dk + "\\command", "", cmd});
    } else ops.push_back({"delete-tree", dk, "", ""});
    struct A { const char* ext; const char* prog; const char* desc; };
    for (const A& a : {A{".dmg", "WSM.MacDiskImage", "macOS Disk Image (WSM)"}, A{".pkg", "WSM.MacPackage", "macOS Installer Package (WSM)"},
                       A{".app", "WSM.MacAppBundle", "macOS Application Bundle (WSM)"}}) {
        const bool on = std::find(in.open_with.begin(), in.open_with.end(), a.ext) != in.open_with.end();
        const std::string prog = std::string("Software\\Classes\\") + a.prog;
        if (on) {
            ops.push_back({"set", std::string("Software\\Classes\\") + a.ext, "", a.prog});
            ops.push_back({"set", prog, "", a.desc});
            ops.push_back({"set", prog + "\\DefaultIcon", "", "\"" + launcher + "\",0"});
            ops.push_back({"set", prog + "\\shell\\open\\command", "", cmd});
        } else {
            ops.push_back({"unclaim", std::string("Software\\Classes\\") + a.ext, "", a.prog});   // default removed only if it is a.prog
        }
    }
    return ops;
}

// ---------------------------------------------------------------- JSON

inline std::string settings_json(const Settings& s) {
    return "{\"update_policy\":" + mj::quote(s.update_policy) + ",\"update_check\":" + mj::quote(s.update_check) + ",\"update_time\":" + mj::quote(s.update_time) +
           ",\"start_vm\":" + (s.start_vm ? "true" : "false") + "}";
}
inline std::string strings_json(const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += (i ? "," : "") + mj::quote(v[i]);
    return o + "]";
}
inline std::string integration_json(const Integration& s) {
    return "{\"ok\":true,\"start_menu_folder\":" + mj::quote(s.start_menu_folder) + ",\"desktop_shortcuts\":" + (s.desktop_shortcuts ? "true" : "false") +
           ",\"context_menu\":" + (s.context_menu ? "true" : "false") + ",\"open_with\":" + strings_json(s.open_with) + "}";
}
inline std::string history_json(const std::vector<HistoryEntry>& h) {
    std::string o = "[";
    for (size_t i = 0; i < h.size(); ++i)
        o += std::string(i ? "," : "") + "{\"at_ms\":" + std::to_string(h[i].at_ms) + ",\"action\":" + mj::quote(h[i].action) + ",\"from\":" + mj::quote(h[i].from) +
             ",\"to\":" + mj::quote(h[i].to) + ",\"result\":" + mj::quote(h[i].result) + ",\"message\":" + mj::quote(h[i].message) + "}";
    return o + "]";
}
inline std::string inspect_json(const InspectResult& r) {
    std::string o = "{\"sha256\":" + mj::quote(r.sha256) + ",\"kind\":" + mj::quote(r.kind) + ",\"at_ms\":" + std::to_string(r.at_ms) + ",\"items\":[";
    for (size_t i = 0; i < r.items.size(); ++i) {
        const auto& x = r.items[i];
        o += std::string(i ? "," : "") + "{\"kind\":" + mj::quote(x.kind) + ",\"id\":" + mj::quote(x.id) + ",\"name\":" + mj::quote(x.name) +
             ",\"version\":" + mj::quote(x.version) + ",\"path\":" + mj::quote(x.path) + ",\"icon\":" + mj::quote(x.icon) + "}";
    }
    return o + "]}";
}

inline std::string store_json(const Store& st) {
    std::string o = "{\"version\":1,\"settings\":" + settings_json(st.settings) + ",\"integration\":" + integration_json(st.integration) +
                    ",\"last_check_ms\":" + std::to_string(st.last_check_ms) + ",\"shortcut_folder_made\":" + mj::quote(st.shortcut_folder_made) + ",\"apps\":{";
    bool first = true;
    for (auto& [id, m] : st.apps) {
        o += std::string(first ? "" : ",") + mj::quote(id) + ":{\"source\":" + mj::quote(m.source) + ",\"policy\":" + mj::quote(m.policy) + ",\"pin\":" + mj::quote(m.pin) +
             ",\"latest\":" + mj::quote(m.latest) + ",\"update\":" + mj::quote(m.update) + ",\"reason\":" + mj::quote(m.reason) + ",\"sha\":" + mj::quote(m.sha) +
             ",\"team\":" + mj::quote(m.team) + ",\"notified\":" + mj::quote(m.notified) + ",\"checked_ms\":" + std::to_string(m.checked_ms) +
             ",\"history\":" + history_json(m.history) + "}";
        first = false;
    }
    o += "},\"inspected\":[";
    for (size_t i = 0; i < st.inspected.size(); ++i) o += (i ? "," : "") + inspect_json(st.inspected[i]);
    return o + "]}";
}

inline bool load_store(const std::string& text, Store& st) {
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) return false;
    Store n;
    std::string err;
    if (auto* s = v.get("settings")) { mj::Value c = *s; patch_settings(c, n.settings, err); }
    if (auto* s = v.get("integration")) {
        mj::Value c = *s;
        c.o.erase(std::remove_if(c.o.begin(), c.o.end(), [](auto& kv) { return kv.first == "ok"; }), c.o.end());
        patch_integration(c, n.integration, err);
    }
    n.last_check_ms = static_cast<int64_t>(v.num("last_check_ms", 0));
    n.shortcut_folder_made = v.str("shortcut_folder_made");
    if (auto* a = v.get("apps"); a && a->is_obj())
        for (auto& [id, x] : a->o) {
            if (!bundle_id_ok(id) || !x.is_obj()) continue;
            AppMeta m;
            m.source = x.str("source"); m.policy = policy_ok(x.str("policy")) ? x.str("policy") : ""; m.pin = x.str("pin"); m.latest = x.str("latest");
            m.update = x.str("update"); m.reason = x.str("reason"); m.sha = x.str("sha"); m.team = x.str("team"); m.notified = x.str("notified");
            m.checked_ms = static_cast<int64_t>(x.num("checked_ms", 0));
            if (auto* h = x.get("history"); h && h->is_arr())
                for (auto& e : h->a) if (e.is_obj()) m.history.push_back({static_cast<int64_t>(e.num("at_ms", 0)), e.str("action"), e.str("from"), e.str("to"), e.str("result"), e.str("message")});
            n.apps[id] = m;
        }
    if (auto* a = v.get("inspected"); a && a->is_arr())
        for (auto& x : a->a) {
            if (!x.is_obj()) continue;
            InspectResult r; r.sha256 = x.str("sha256"); r.kind = x.str("kind"); r.at_ms = static_cast<int64_t>(x.num("at_ms", 0));
            if (auto* it = x.get("items"); it && it->is_arr())
                for (auto& i : it->a) if (i.is_obj()) r.items.push_back({i.str("kind"), i.str("id"), i.str("name"), i.str("version"), i.str("path"), i.str("icon")});
            if (r.sha256.size() == 64) n.inspected.push_back(r);
        }
    st = n;
    return true;
}

inline void add_history(AppMeta& m, HistoryEntry e) {
    m.history.push_back(std::move(e));
    if (m.history.size() > 20) m.history.erase(m.history.begin(), m.history.end() - 20);
}
inline void remember_inspect(Store& st, const InspectResult& r) {
    st.inspected.erase(std::remove_if(st.inspected.begin(), st.inspected.end(), [&](auto& x) { return x.sha256 == r.sha256; }), st.inspected.end());
    st.inspected.push_back(r);
    if (st.inspected.size() > 50) st.inspected.erase(st.inspected.begin(), st.inspected.end() - 50);
}
inline const InspectResult* find_inspect(const Store& st, const std::string& sha) {
    for (auto& r : st.inspected) if (r.sha256 == sha) return &r;
    return nullptr;
}

}  // namespace wsm::library
