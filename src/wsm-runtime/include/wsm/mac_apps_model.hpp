#pragma once
// Running-apps mirroring, host side: the pure model (no OS calls, unit tested by wsm_mac_apps_tests on
// any platform). Contract: docs/mac-apps-mirroring.md.
//
//   guest -> host  A <base64(json)>   every app running on the Mac, windowless ones included
//                  M <base64(json)>   the frontmost Mac app's menu bar
//   host -> guest  ACTIVATE <bundle> | HIDE <bundle> | QUIT <bundle> | APPS_SYNC   (send_guest_command)
//
// What this gives the Windows side:
//   - Model: the latest A/M snapshot merged with the windows WSM shows on Windows (per bundle id);
//   - tray_section(): the "Running on the Mac" part of the tray menu (click = activate, right-click
//     menu = Show / Hide / Quit), with stable command ids and decode_tray_id();
//   - taskbar_entries(): one entry per Mac app for the single "WSM Mac" taskbar button / jump list,
//     windowless apps included (see the doc for the ICustomDestinationList wiring);
//   - handle_api(): GET /api/mac/apps, GET /api/mac/menubar, POST /api/mac/apps/{activate,hide,quit}.
// Everything coming from the guest is untrusted text: lengths are clipped, bundle ids validated, and a
// command line is only ever built from a validated bundle id.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // base64 helpers, valid_bundle_id

namespace wsm::runtime::macapps {

inline constexpr size_t kMaxLineBytes = 1024 * 1024;   // one A/M line
inline constexpr size_t kMaxApps = 512;
inline constexpr size_t kMaxMenuNodes = 400;
inline constexpr size_t kMaxText = 256;
inline constexpr int64_t kStaleMs = 15 * 60 * 1000;    // no A line for this long: the list is not trusted

enum class Policy { Regular, Accessory, Prohibited };
enum class Verb { Activate, Hide, Quit };

struct MacApp {
    std::string bundle, name, icon, path, badge;
    long pid = 0;
    Policy policy = Policy::Regular;
    bool hidden = false, active = false;
    int mac_windows = -1;       // windows the Mac reports (-1 unknown)
    int windows_on_host = 0;    // windows WSM shows on Windows for this bundle (set_host_windows)
    bool operator==(const MacApp&) const = default;
};

struct MenuItem {
    std::string title, key;
    int mods = 0;               // bit 0 command, 1 shift, 2 option, 3 control
    bool enabled = true, separator = false;
    std::vector<MenuItem> items;
};
struct MenuBar {
    std::string bundle, name;
    long pid = 0;
    bool ax = false, truncated = false;
    std::vector<MenuItem> items;
};

inline const char* policy_name(Policy p) { return p == Policy::Regular ? "regular" : p == Policy::Accessory ? "accessory" : "prohibited"; }
inline const char* verb_name(Verb v) { return v == Verb::Activate ? "ACTIVATE" : v == Verb::Hide ? "HIDE" : "QUIT"; }
inline bool bundle_valid(const std::string& b) {
    return nt::valid_bundle_id(b) && b.size() <= 255 && b[0] != '.' && b[0] != '-';
}
// Same list as the guest (common/wsm_apps.c): quitting these would break the Mac session.
inline bool quit_protected(const std::string& b) {
    static const char* const keep[] = {
        "com.apple.dock", "com.apple.finder", "com.apple.loginwindow", "com.apple.systemuiserver",
        "com.apple.controlcenter", "com.apple.notificationcenterui", "com.apple.windowmanager",
        "com.apple.spotlight", "com.apple.textinputmenuagent", "com.apple.wallpaper.agent",
        "com.apple.universalaccessauthwarn", "com.apple.setupassistant", "com.wsm.apps",
    };
    std::string l = b;
    for (auto& c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* k : keep) if (l == k) return true;
    return false;
}
// The host -> guest line, or "" when it must not be sent.
inline std::string command_line(Verb v, const std::string& bundle) {
    if (!bundle_valid(bundle)) return {};
    if (v == Verb::Quit && quit_protected(bundle)) return {};
    return std::string(verb_name(v)) + " " + bundle;
}
inline std::string sync_command() { return "APPS_SYNC"; }

inline std::string clip(const std::string& s, size_t max = kMaxText) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // not inside a UTF-8 sequence
    return s.substr(0, n);
}

// Payload of an A line (the part after "A "). Invalid entries are skipped, not fatal.
inline bool parse_apps(const std::string& b64, std::vector<MacApp>& out, std::string& err) {
    out.clear();
    if (b64.size() > kMaxLineBytes) { err = "line too long"; return false; }
    std::string json;
    if (!nt::b64_decode_strict(b64, json)) { err = "bad base64"; return false; }
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) { err = "bad json"; return false; }
    if (v.num("v", 0) != 1) { err = "unknown version"; return false; }
    const mj::Value* apps = v.get("apps");
    if (!apps || !apps->is_arr()) { err = "no apps"; return false; }
    for (const auto& a : apps->a) {
        if (out.size() >= kMaxApps) break;
        if (!a.is_obj()) continue;
        MacApp m;
        m.bundle = a.str("bundle");
        if (!bundle_valid(m.bundle)) continue;
        double pid = a.num("pid", 0);
        if (pid <= 0 || pid > 1e9) continue;
        m.pid = static_cast<long>(pid);
        m.name = clip(a.str("name", m.bundle));
        if (m.name.empty()) m.name = m.bundle;
        std::string pol = a.str("policy", "regular");
        m.policy = pol == "accessory" ? Policy::Accessory : pol == "prohibited" ? Policy::Prohibited : Policy::Regular;
        m.hidden = a.boolean("hidden", false);
        m.active = a.boolean("active", false);
        double w = a.num("windows", -1);
        m.mac_windows = w < 0 ? -1 : w > 10000 ? 10000 : static_cast<int>(w);
        m.badge = clip(a.str("badge"), 32);
        m.icon = clip(a.str("icon"), 1024);
        m.path = clip(a.str("path"), 1024);
        out.push_back(std::move(m));
    }
    return true;
}

namespace detail {
inline void parse_items(const mj::Value& arr, std::vector<MenuItem>& out, int depth, size_t& budget) {
    if (!arr.is_arr() || depth > 3) return;
    for (const auto& it : arr.a) {
        if (budget == 0) return;
        if (!it.is_obj()) continue;
        --budget;
        MenuItem m;
        m.title = clip(it.str("title"), 200);
        m.key = clip(it.str("key"), 8);
        m.mods = static_cast<int>(it.num("mods", 0)) & 15;
        m.enabled = it.boolean("enabled", true);
        m.separator = it.boolean("separator", false);
        if (const mj::Value* k = it.get("items")) parse_items(*k, m.items, depth + 1, budget);
        out.push_back(std::move(m));
    }
}
}  // namespace detail

inline bool parse_menu(const std::string& b64, MenuBar& out, std::string& err) {
    out = MenuBar{};
    if (b64.size() > kMaxLineBytes) { err = "line too long"; return false; }
    std::string json;
    if (!nt::b64_decode_strict(b64, json)) { err = "bad base64"; return false; }
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) { err = "bad json"; return false; }
    if (v.num("v", 0) != 1) { err = "unknown version"; return false; }
    out.bundle = v.str("bundle");
    if (!out.bundle.empty() && !bundle_valid(out.bundle)) { err = "bad bundle"; return false; }
    out.name = clip(v.str("name"));
    double pid = v.num("pid", 0);
    out.pid = pid > 0 && pid < 1e9 ? static_cast<long>(pid) : 0;
    out.ax = v.boolean("ax", false);
    out.truncated = v.boolean("truncated", false);
    size_t budget = kMaxMenuNodes;
    if (const mj::Value* items = v.get("items")) detail::parse_items(*items, out.items, 0, budget);
    return true;
}

// A window WSM shows on Windows, as the streamer's window table knows it.
struct HostWindow { std::string bundle; uint64_t wid = 0; };

class Model {
public:
    // Returns true when the list changed.
    bool set_apps(std::vector<MacApp> apps, int64_t now_ms) {
        for (auto& a : apps) a.windows_on_host = count_host(a.bundle);
        updated_ms_ = now_ms;
        have_ = true;
        if (apps == apps_) return false;
        apps_ = std::move(apps);
        return true;
    }
    bool on_line(char kind, const std::string& payload, int64_t now_ms, std::string& err) {
        if (kind == 'A') { std::vector<MacApp> v; if (!parse_apps(payload, v, err)) return false; set_apps(std::move(v), now_ms); return true; }
        if (kind == 'M') { MenuBar m; if (!parse_menu(payload, m, err)) return false; menu_ = std::move(m); return true; }
        err = "not an A or M line";
        return false;
    }
    void set_menu(MenuBar m) { menu_ = std::move(m); }
    void set_host_windows(const std::vector<HostWindow>& w) {
        host_.clear();
        for (const auto& h : w) if (!h.bundle.empty()) ++host_[h.bundle];
        for (auto& a : apps_) a.windows_on_host = count_host(a.bundle);
    }
    // The Mac stopped (disconnected, paused for long): nothing is known any more.
    void clear() { apps_.clear(); menu_ = MenuBar{}; have_ = false; updated_ms_ = 0; }
    bool known(int64_t now_ms) const { return have_ && now_ms - updated_ms_ < kStaleMs; }
    const std::vector<MacApp>& apps() const { return apps_; }
    const MenuBar& menu() const { return menu_; }
    const MacApp* find(const std::string& bundle) const {
        for (const auto& a : apps_) if (a.bundle == bundle) return &a;
        return nullptr;
    }
    // Ordered for display: regular apps, then menu-bar apps, then background; by name within each.
    std::vector<MacApp> sorted() const {
        std::vector<MacApp> v = apps_;
        std::stable_sort(v.begin(), v.end(), [](const MacApp& a, const MacApp& b) {
            if (a.policy != b.policy) return a.policy < b.policy;
            return lowercase(a.name) < lowercase(b.name);
        });
        return v;
    }

    std::string apps_json(int64_t now_ms) const {
        std::string o = "{\"known\":" + std::string(known(now_ms) ? "true" : "false") +
                        ",\"updated_ms\":" + std::to_string(updated_ms_) + ",\"apps\":[";
        bool first = true;
        for (const auto& a : sorted()) {
            if (!first) o += ',';
            first = false;
            o += "{\"bundle\":" + mj::quote(a.bundle) + ",\"name\":" + mj::quote(a.name) + ",\"pid\":" + std::to_string(a.pid) +
                 ",\"policy\":\"" + policy_name(a.policy) + "\",\"hidden\":" + (a.hidden ? "true" : "false") +
                 ",\"active\":" + (a.active ? "true" : "false") + ",\"mac_windows\":" + std::to_string(a.mac_windows) +
                 ",\"windows_on_host\":" + std::to_string(a.windows_on_host) + ",\"badge\":" + mj::quote(a.badge) +
                 ",\"icon\":" + mj::quote(a.icon) + ",\"can_quit\":" + (quit_protected(a.bundle) ? "false" : "true") + "}";
        }
        return o + "]}";
    }
    std::string menu_json() const {
        std::string o = "{\"bundle\":" + mj::quote(menu_.bundle) + ",\"name\":" + mj::quote(menu_.name) +
                        ",\"pid\":" + std::to_string(menu_.pid) + ",\"ax\":" + (menu_.ax ? "true" : "false") +
                        ",\"truncated\":" + (menu_.truncated ? "true" : "false") + ",\"items\":";
        items_json(menu_.items, o);
        return o + "}";
    }

private:
    static std::string lowercase(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
    int count_host(const std::string& b) const { auto it = host_.find(b); return it == host_.end() ? 0 : it->second; }
    static void items_json(const std::vector<MenuItem>& v, std::string& o) {
        o += '[';
        for (size_t i = 0; i < v.size(); ++i) {
            const auto& m = v[i];
            if (i) o += ',';
            o += "{\"title\":" + mj::quote(m.title) + ",\"enabled\":" + (m.enabled ? "true" : "false");
            if (m.separator) o += ",\"separator\":true";
            if (!m.key.empty()) o += ",\"key\":" + mj::quote(m.key) + ",\"mods\":" + std::to_string(m.mods);
            if (!m.items.empty()) { o += ",\"items\":"; items_json(m.items, o); }
            o += '}';
        }
        o += ']';
    }
    std::vector<MacApp> apps_;
    MenuBar menu_;
    std::map<std::string, int> host_;
    int64_t updated_ms_ = 0;
    bool have_ = false;
};

// ---------------------------------------------------------------- tray: "Running on the Mac"
// Ids: kTrayBase + index * 4 + action. index is the position in the list the menu was built from, so
// the caller keeps that list (TraySection::bundles) until the menu closes.
inline constexpr int kTrayBase = 0x4000;
inline constexpr int kTrayMaxApps = 40;
enum class TrayAppAction { Activate = 0, Hide = 1, Quit = 2, Show = 3 };

struct TrayAppItem {
    int id = 0;                   // left click: Activate
    std::string label;            // "Safari", "Mail  (3)", "Notes (hidden)"
    std::string icon;             // guest path of the PNG (fetch through copy_from_guest, cache by bundle)
    std::string bundle;
    bool header = false;          // a disabled group label ("Apps", "Menu bar", "Background")
    bool separator = false;
    std::vector<std::pair<int, std::string>> context;   // right-click: (id, label), disabled ones left out
    std::vector<TrayAppItem> submenu;                  // the "Background (N)" group
};
struct TraySection {
    std::vector<TrayAppItem> items;
    std::vector<std::string> bundles;   // index -> bundle, for decode_tray_id
};

inline TrayAppItem tray_header(std::string label) { TrayAppItem h; h.label = std::move(label); h.header = true; return h; }

inline TraySection tray_section(const Model& m, int64_t now_ms, size_t max_items = kTrayMaxApps) {
    TraySection s;
    if (!m.known(now_ms)) {
        s.items.push_back(tray_header("Running on the Mac: not connected"));
        return s;
    }
    auto entry = [&](const MacApp& a) {
        int idx = static_cast<int>(s.bundles.size());
        s.bundles.push_back(a.bundle);
        TrayAppItem it;
        it.id = kTrayBase + idx * 4 + static_cast<int>(TrayAppAction::Activate);
        it.label = a.name;
        if (!a.badge.empty()) it.label += "  (" + a.badge + ")";
        if (a.hidden) it.label += " (hidden)";
        it.icon = a.icon;
        it.bundle = a.bundle;
        it.context.push_back({kTrayBase + idx * 4 + static_cast<int>(TrayAppAction::Show), "Show"});
        if (!a.hidden && a.policy == Policy::Regular) it.context.push_back({kTrayBase + idx * 4 + static_cast<int>(TrayAppAction::Hide), "Hide"});
        if (!quit_protected(a.bundle)) it.context.push_back({kTrayBase + idx * 4 + static_cast<int>(TrayAppAction::Quit), "Quit"});
        return it;
    };
    auto v = m.sorted();
    size_t shown = 0, background = 0;
    Policy group = Policy::Regular;
    bool any = false;
    TrayAppItem bg;
    for (const auto& a : v) {
        if (a.policy == Policy::Prohibited) {
            if (bg.submenu.size() < max_items) bg.submenu.push_back(entry(a));
            ++background;
            continue;
        }
        if (shown >= max_items) continue;
        if (!any || a.policy != group) {
            s.items.push_back(tray_header(a.policy == Policy::Regular ? "Running on the Mac" : "In the Mac menu bar"));
            group = a.policy;
            any = true;
        }
        s.items.push_back(entry(a));
        ++shown;
    }
    if (background) {
        bg.label = "Background (" + std::to_string(background) + ")";
        s.items.push_back(std::move(bg));
    }
    if (!any && !background) s.items.push_back(tray_header("Running on the Mac: nothing"));
    return s;
}

struct TrayCommand { std::string bundle; Verb verb = Verb::Activate; };
// Maps a clicked id back to the command. Show = Activate (unhide + bring forward).
inline std::optional<TrayCommand> decode_tray_id(const TraySection& s, int id) {
    if (id < kTrayBase) return std::nullopt;
    int k = id - kTrayBase, idx = k / 4, act = k % 4;
    if (idx < 0 || static_cast<size_t>(idx) >= s.bundles.size()) return std::nullopt;
    TrayCommand c{s.bundles[static_cast<size_t>(idx)], Verb::Activate};
    if (act == static_cast<int>(TrayAppAction::Hide)) c.verb = Verb::Hide;
    else if (act == static_cast<int>(TrayAppAction::Quit)) c.verb = Verb::Quit;
    if (command_line(c.verb, c.bundle).empty()) return std::nullopt;
    return c;
}

// ---------------------------------------------------------------- taskbar / jump list
// One "WSM Mac" taskbar button (its own AUMID) whose jump list lists the Mac apps: apps with windows
// on Windows already have their own taskbar buttons (set_window_identity), so they are listed under
// "Open" only; windowless apps (menu bar / background) are what the button exists for.
struct TaskbarEntry {
    std::string bundle, title, icon;
    std::string category;      // "Running on the Mac" | "In the Mac menu bar" | "Open in windows"
    std::string arguments;     // for the IShellLink: wsmlaunch.exe --mac-app activate <bundle> (GUI: no console flash)
    bool operator==(const TaskbarEntry&) const = default;
};
inline std::vector<TaskbarEntry> taskbar_entries(const Model& m, int64_t now_ms, size_t max_items = 20) {
    std::vector<TaskbarEntry> out;
    if (!m.known(now_ms)) return out;
    for (const auto& a : m.sorted()) {
        if (out.size() >= max_items) break;
        if (a.policy == Policy::Prohibited) continue;
        TaskbarEntry e;
        e.bundle = a.bundle;
        e.title = a.badge.empty() ? a.name : a.name + " (" + a.badge + ")";
        e.icon = a.icon;
        e.category = a.windows_on_host > 0 ? "Open in windows" : a.policy == Policy::Accessory ? "In the Mac menu bar" : "Running on the Mac";
        e.arguments = "--mac-app activate " + a.bundle;
        out.push_back(std::move(e));
    }
    return out;
}

// ---------------------------------------------------------------- Dock badges on taskbar buttons
// The Dock badge as a taskbar overlay (ITaskbarList3::SetOverlayIcon): at most 3 characters. Counts over
// 99 become "99+"; any other text (macOS apps put "!", "•", "New", ...) shows as its first character, or
// "•" when that is not plain ASCII. "" = no overlay.
inline std::string badge_overlay_text(const std::string& badge) {
    size_t b = 0, e = badge.size();
    while (b < e && std::isspace(static_cast<unsigned char>(badge[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(badge[e - 1]))) --e;
    const std::string t = badge.substr(b, e - b);
    if (t.empty()) return {};
    bool digits = t.size() <= 9;
    for (char c : t) digits = digits && c >= '0' && c <= '9';
    if (digits) {
        const long n = std::strtol(t.c_str(), nullptr, 10);
        if (n <= 0) return {};
        return n > 99 ? "99+" : std::to_string(n);
    }
    const unsigned char c = static_cast<unsigned char>(t[0]);
    return (c > 0x20 && c < 0x7F) ? std::string(1, static_cast<char>(c)) : "\xE2\x80\xA2";   // U+2022
}
// What a screen reader says for the overlay.
inline std::string badge_description(const std::string& name, const std::string& badge) {
    const std::string t = badge_overlay_text(badge);
    if (t.empty()) return {};
    return name + ": " + (std::isdigit(static_cast<unsigned char>(t[0])) ? t + " new" : "badge");
}
// Which windows need their overlay changed: call with every window shown on Windows (bundle, window id)
// after each update; returns (window id, overlay text) for windows whose overlay differs from the last
// call ("" clears it). Windows that closed are forgotten. A stale or cleared model clears every badge.
class BadgeTracker {
public:
    struct Change { uint64_t wid = 0; std::string text, description; };
    std::vector<Change> changes(const Model& m, const std::vector<HostWindow>& windows, int64_t now_ms) {
        std::vector<Change> out;
        std::map<uint64_t, std::string> next;
        const bool known = m.known(now_ms);
        for (const auto& w : windows) {
            const MacApp* a = known ? m.find(w.bundle) : nullptr;
            const std::string t = a ? badge_overlay_text(a->badge) : std::string();
            next[w.wid] = t;
            auto it = applied_.find(w.wid);
            const std::string before = it == applied_.end() ? std::string() : it->second;
            if (t != before) out.push_back({w.wid, t, a ? badge_description(a->name, a->badge) : std::string()});
        }
        applied_.clear();
        for (auto& [wid, t] : next) if (!t.empty()) applied_[wid] = t;
        return out;
    }
private:
    std::map<uint64_t, std::string> applied_;   // windows with an overlay now
};

// The "WSM Mac" taskbar button is shown while some Mac app has no window on Windows (apps with windows
// already have their own buttons). Its jump list still lists every entry.
inline bool taskbar_button_wanted(const std::vector<TaskbarEntry>& entries) {
    for (const auto& e : entries) if (e.category != "Open in windows") return true;
    return false;
}
// Entries the user removed from the jump list ("Remove from this list") must not be added again:
// ICustomDestinationList::AppendCategory fails for the whole category if one is. removed_arguments are
// the IShellLink arguments of BeginList's removed destinations.
inline std::vector<TaskbarEntry> without_removed(std::vector<TaskbarEntry> entries, const std::vector<std::string>& removed_arguments) {
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const TaskbarEntry& e) {
        return std::find(removed_arguments.begin(), removed_arguments.end(), e.arguments) != removed_arguments.end();
    }), entries.end());
    return entries;
}
// Committing a jump list is slow and Explorer rate-limits it: commit a changed list at most every 5 s.
class JumpListThrottle {
public:
    static constexpr int64_t kMinGapMs = 5000;
    bool due(const std::vector<TaskbarEntry>& entries, int64_t now_ms) const {
        if (committed_ && entries == last_) return false;
        return last_ms_ < 0 || now_ms - last_ms_ >= kMinGapMs;
    }
    void committed(const std::vector<TaskbarEntry>& entries, int64_t now_ms) { last_ = entries; last_ms_ = now_ms; committed_ = true; }
    void reset() { committed_ = false; last_.clear(); }   // the list was deleted: the next update commits
private:
    std::vector<TaskbarEntry> last_;
    int64_t last_ms_ = -1;
    bool committed_ = false;
};

// ---------------------------------------------------------------- daemon endpoints
// Wire into wsmd's HTTP handler: `if (auto r = macapps::handle_api(method, path, body, model, now, send)) resp = ...`.
// send: WindowStreamer::send_guest_command. stub_model() below feeds the Manager page without a Mac.
struct ApiResponse { int status = 200; std::string json; };
inline std::optional<ApiResponse> handle_api(const std::string& method, const std::string& path, const std::string& body,
                                             const Model& m, int64_t now_ms,
                                             const std::function<bool(const std::string&)>& send) {
    if (method == "GET" && path == "/api/mac/apps") return ApiResponse{200, m.apps_json(now_ms)};
    if (method == "GET" && path == "/api/mac/menubar") return ApiResponse{200, m.menu_json()};
    if (method == "POST" && path == "/api/mac/apps/sync") {
        bool ok = send && send(sync_command());
        return ApiResponse{ok ? 200 : 503, std::string("{\"ok\":") + (ok ? "true" : "false") + "}"};
    }
    static const std::pair<const char*, Verb> verbs[] = {
        {"/api/mac/apps/activate", Verb::Activate}, {"/api/mac/apps/hide", Verb::Hide}, {"/api/mac/apps/quit", Verb::Quit}};
    for (const auto& [p, verb] : verbs) {
        if (path != p) continue;
        if (method != "POST") return ApiResponse{405, "{\"ok\":false,\"error\":\"method\"}"};
        mj::Value v;
        if (!mj::parse(body, v) || !v.is_obj()) return ApiResponse{400, "{\"ok\":false,\"error\":\"bad json\"}"};
        std::string bundle = v.str("bundle");
        std::string line = command_line(verb, bundle);
        if (line.empty()) return ApiResponse{400, "{\"ok\":false,\"error\":\"" + std::string(bundle_valid(bundle) ? "protected" : "bad bundle") + "\"}"};
        if (verb != Verb::Activate && !m.find(bundle)) return ApiResponse{404, "{\"ok\":false,\"error\":\"not running\"}"};
        bool ok = send && send(line);
        return ApiResponse{ok ? 200 : 503, std::string("{\"ok\":") + (ok ? "true" : "false") + (ok ? "}" : ",\"error\":\"mac not connected\"}")};
    }
    return std::nullopt;
}

// ---------------------------------------------------------------- `wsm mac-app` (CLI and jump list)
//   wsm mac-app list [--json]                  the Mac's running apps
//   wsm mac-app activate|hide|quit <bundle>    POST /api/mac/apps/<verb>
//   wsm mac-app sync                           ask the Mac for a fresh A line
// call: one request to wsmd (status 0 = wsmd not running). args: the words after "mac-app".
// Returns the process exit code: 0 ok, 1 failed, 2 usage.
using DaemonCall = std::function<int(const std::string& method, const std::string& path, const std::string& body, std::string& out)>;
inline int cli_command(const std::vector<std::string>& args, const DaemonCall& call, std::ostream& out, std::ostream& err) {
    auto usage = [&] { err << "usage: wsm mac-app list [--json] | activate|hide|quit <bundle id> | sync\n"; return 2; };
    const std::string sub = args.empty() ? "list" : args[0];
    std::string body;
    auto failed = [&](int code) {
        if (code == 0) { err << "WSM is not running (wsmd does not answer on 127.0.0.1:17421)\n"; return 1; }
        mj::Value v;
        std::string e = mj::parse(body, v) && v.is_obj() ? v.str("error") : "";
        if (code == 503 && e.empty()) e = "mac not connected";
        err << "wsm mac-app " << sub << ": " << (e.empty() ? "request failed (" + std::to_string(code) + ")" : e) << "\n";
        return 1;
    };
    if (sub == "list") {
        const bool json = args.size() > 1 && args[1] == "--json";
        if (args.size() > (json ? 2u : 1u)) return usage();
        const int code = call("GET", "/api/mac/apps", "", body);
        if (code != 200) return failed(code);
        if (json) { out << body << "\n"; return 0; }
        mj::Value v;
        if (!mj::parse(body, v) || !v.is_obj()) { err << "wsm mac-app list: bad answer from wsmd\n"; return 1; }
        if (!v.boolean("known", false)) { out << "The Mac is not connected (no app list).\n"; return 0; }
        const mj::Value* apps = v.get("apps");
        if (!apps || !apps->is_arr() || apps->a.empty()) { out << "No apps running.\n"; return 0; }
        for (const auto& a : apps->a) {
            if (!a.is_obj()) continue;
            std::string flags;
            const std::string policy = a.str("policy");
            if (policy == "accessory") flags += " [menu bar]";
            else if (policy == "prohibited") flags += " [background]";
            if (a.boolean("active", false)) flags += " [front]";
            if (a.boolean("hidden", false)) flags += " [hidden]";
            if (!a.str("badge").empty()) flags += " (" + a.str("badge") + ")";
            out << a.str("name") << "  " << a.str("bundle") << flags << "\n";
        }
        return 0;
    }
    if (sub == "sync") {
        if (args.size() != 1) return usage();
        const int code = call("POST", "/api/mac/apps/sync", "", body);
        return code == 200 ? 0 : failed(code);
    }
    if (sub == "activate" || sub == "hide" || sub == "quit") {
        if (args.size() != 2) return usage();
        if (!bundle_valid(args[1])) { err << "wsm mac-app: not a bundle id: " << args[1] << "\n"; return 2; }
        const int code = call("POST", "/api/mac/apps/" + sub, "{\"bundle\":" + mj::quote(args[1]) + "}", body);
        return code == 200 ? 0 : failed(code);
    }
    return usage();
}

// Sample data for UI work without a Mac (Manager page, tray): what a typical A line gives.
inline Model stub_model(int64_t now_ms) {
    Model m;
    std::vector<MacApp> v(4);
    v[0].bundle = "com.apple.Safari"; v[0].name = "Safari"; v[0].pid = 501; v[0].active = true; v[0].mac_windows = 2;
    v[1].bundle = "com.apple.mail"; v[1].name = "Mail"; v[1].pid = 502; v[1].badge = "3"; v[1].mac_windows = 0;
    v[2].bundle = "com.example.menubar"; v[2].name = "Menu Bar Clock"; v[2].pid = 503; v[2].policy = Policy::Accessory; v[2].mac_windows = 0;
    v[3].bundle = "com.example.sync"; v[3].name = "Sync Helper"; v[3].pid = 504; v[3].policy = Policy::Prohibited; v[3].mac_windows = 0;
    m.set_apps(std::move(v), now_ms);
    m.set_host_windows({{"com.apple.Safari", 1}, {"com.apple.Safari", 2}});
    MenuBar mb; mb.bundle = "com.apple.Safari"; mb.name = "Safari"; mb.pid = 501; mb.ax = true;
    MenuItem file; file.title = "File";
    MenuItem nw; nw.title = "New Window"; nw.key = "N"; nw.mods = 1;
    file.items.push_back(nw);
    mb.items.push_back(file);
    m.set_menu(mb);
    return m;
}

}  // namespace wsm::runtime::macapps
