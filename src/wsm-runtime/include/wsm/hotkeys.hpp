#pragma once
// Global hotkeys, pure part: parsing, formatting, conflict detection, the settings file and the
// launcher's search ranking. No Win32 here (see hotkey_manager.hpp), so it is unit tested.
#include "wsm/desktop_input.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wsm::runtime::hotkeys {

enum class Action { ShowHide, Launcher, PauseResume, DesktopToggle };

inline const char* action_key(Action a) {
    switch (a) {
    case Action::ShowHide: return "show-hide";
    case Action::Launcher: return "launcher";
    case Action::PauseResume: return "pause-resume";
    case Action::DesktopToggle: return "desktop";
    }
    return "";
}
inline bool action_from_key(const std::string& k, Action& out) {
    for (Action a : {Action::ShowHide, Action::Launcher, Action::PauseResume, Action::DesktopToggle})
        if (k == action_key(a)) { out = a; return true; }
    return false;
}
inline const char* action_label(Action a) {
    switch (a) {
    case Action::ShowHide: return "Show or hide all Mac windows";
    case Action::Launcher: return "Quick launcher";
    case Action::PauseResume: return "Pause or resume macOS";
    case Action::DesktopToggle: return "Mac Desktop";
    }
    return "";
}

// mods use the Win32 MOD_* values: 1 Alt, 2 Ctrl, 4 Shift, 8 Win.
using Chord = desktop::Hotkey;

namespace detail {
inline std::string lower(std::string s) { for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
struct Named { const char* name; uint32_t vk; };
inline const Named* named_keys(size_t& n) {
    static const Named k[] = {
        {"space", 0x20}, {"enter", 0x0D}, {"tab", 0x09}, {"esc", 0x1B}, {"escape", 0x1B}, {"backspace", 0x08},
        {"insert", 0x2D}, {"delete", 0x2E}, {"home", 0x24}, {"end", 0x23}, {"pageup", 0x21}, {"pagedown", 0x22},
        {"left", 0x25}, {"up", 0x26}, {"right", 0x27}, {"down", 0x28}, {"`", 0xC0}, {"-", 0xBD}, {"=", 0xBB},
    };
    n = sizeof(k) / sizeof(k[0]);
    return k;
}
} // namespace detail

// "Ctrl+Alt+Space", "ctrl + shift + f9" ... A chord needs at least one modifier (a bare key would steal typing).
inline Chord parse_chord(const std::string& text_in) {
    std::string text;
    for (char c : text_in) if (c != ' ') text += c;
    Chord hk;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t plus = text.find('+', pos);
        std::string tok = text.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        if (tok.empty() && plus != std::string::npos && plus + 1 == text.size()) tok = "+";   // "Ctrl++"
        const std::string t = detail::lower(tok);
        if (t == "ctrl" || t == "control") hk.mods |= 2;
        else if (t == "alt") hk.mods |= 1;
        else if (t == "shift") hk.mods |= 4;
        else if (t == "win" || t == "windows" || t == "super") hk.mods |= 8;
        else {
            if (hk.vk) return {};                                   // two main keys
            size_t n = 0; const auto* named = detail::named_keys(n);
            bool found = false;
            for (size_t i = 0; i < n; ++i) if (t == named[i].name) { hk.vk = named[i].vk; found = true; }
            if (!found) {
                if (t.size() == 1 && std::isalnum(static_cast<unsigned char>(t[0]))) hk.vk = static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(t[0])));
                else if (t.size() >= 2 && t.size() <= 3 && t[0] == 'f' && std::isdigit(static_cast<unsigned char>(t[1]))) {
                    const int f = std::atoi(t.c_str() + 1);
                    if (f < 1 || f > 24) return {};
                    hk.vk = 0x6F + static_cast<uint32_t>(f);
                } else return {};
            }
        }
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    hk.valid = hk.vk != 0 && hk.mods != 0;
    return hk;
}

// Canonical text: modifiers in Ctrl, Alt, Shift, Win order, then the key. Empty for an invalid chord.
inline std::string format_chord(const Chord& c) {
    if (!c.valid) return "";
    std::string s;
    if (c.mods & 2) s += "Ctrl+";
    if (c.mods & 1) s += "Alt+";
    if (c.mods & 4) s += "Shift+";
    if (c.mods & 8) s += "Win+";
    size_t n = 0; const auto* named = detail::named_keys(n);
    bool done = false;
    for (size_t i = 0; i < n && !done; ++i) if (named[i].vk == c.vk) {
        std::string nm = named[i].name;
        if (nm == "escape") continue;
        if (nm.size() > 1) { nm[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(nm[0]))); if (nm == "Pageup") nm = "PageUp"; if (nm == "Pagedown") nm = "PageDown"; }
        s += nm; done = true;
    }
    if (!done) {
        if (c.vk >= 0x70 && c.vk <= 0x87) s += "F" + std::to_string(c.vk - 0x6F);
        else s += static_cast<char>(c.vk);
    }
    return s;
}

// Text a user typed -> the canonical text, or empty (invalid).
inline std::string normalize(const std::string& text) { return format_chord(parse_chord(text)); }

struct Binding { Action action; std::string text; };   // text empty = off

struct Config {
    std::vector<Binding> bindings;
    const Binding* find(Action a) const { for (auto& b : bindings) if (b.action == a) return &b; return nullptr; }
    Binding* find(Action a) { for (auto& b : bindings) if (b.action == a) return &b; return nullptr; }
};

// The shipped defaults. Ctrl+Alt+M is the Mac Desktop toggle (and was taken by another program on the
// owner's PC), so the new ones avoid it.
inline Config default_config(const std::string& desktop_text = "Ctrl+Alt+M") {
    Config c;
    c.bindings = {
        {Action::DesktopToggle, desktop_text},
        {Action::ShowHide, "Ctrl+Alt+H"},
        {Action::Launcher, "Ctrl+Alt+Space"},
        {Action::PauseResume, "Ctrl+Alt+P"},
    };
    return c;
}

struct Conflict { Action a; Action b; std::string chord; };

// Two actions on the same chord. Only one of them could ever register.
inline std::vector<Conflict> find_conflicts(const Config& c) {
    std::vector<Conflict> out;
    for (size_t i = 0; i < c.bindings.size(); ++i) {
        const auto ci = parse_chord(c.bindings[i].text);
        if (!ci.valid) continue;
        for (size_t j = i + 1; j < c.bindings.size(); ++j) {
            const auto cj = parse_chord(c.bindings[j].text);
            if (cj.valid && cj.mods == ci.mods && cj.vk == ci.vk) out.push_back({c.bindings[i].action, c.bindings[j].action, format_chord(ci)});
        }
    }
    return out;
}

// ---- the settings file: {"show-hide":"Ctrl+Alt+H","launcher":"","pause-resume":"Ctrl+Alt+P"}
inline std::string to_json(const Config& c) {
    std::string s = "{";
    for (size_t i = 0; i < c.bindings.size(); ++i) {
        if (i) s += ",";
        s += "\""; s += action_key(c.bindings[i].action); s += "\":\"" + normalize(c.bindings[i].text) + "\"";
    }
    return s + "}";
}

// Reads `"key":"value"` pairs; unknown keys and invalid chords are ignored (the default stays).
inline Config from_json(const std::string& json, const Config& base) {
    Config c = base;
    size_t pos = 0;
    while ((pos = json.find('"', pos)) != std::string::npos) {
        const size_t ke = json.find('"', pos + 1);
        if (ke == std::string::npos) break;
        const std::string key = json.substr(pos + 1, ke - pos - 1);
        size_t colon = json.find(':', ke);
        size_t vs = colon == std::string::npos ? std::string::npos : json.find('"', colon);
        if (vs == std::string::npos) break;
        const size_t ve = json.find('"', vs + 1);
        if (ve == std::string::npos) break;
        const std::string val = json.substr(vs + 1, ve - vs - 1);
        Action a;
        if (action_from_key(key, a)) {
            if (val.empty()) { if (auto* b = c.find(a)) b->text.clear(); }
            else { const std::string n = normalize(val); if (!n.empty()) if (auto* b = c.find(a)) b->text = n; }
        }
        pos = ve + 1;
    }
    return c;
}

// ---- quick launcher ranking: which installed apps match what was typed, best first.
// 0 = no match. Higher is better: exact > prefix > word prefix > substring > letters in order.
inline int match_score(const std::string& query_in, const std::string& name_in) {
    const std::string q = detail::lower(query_in), n = detail::lower(name_in);
    if (q.empty()) return 1;
    if (n == q) return 1000;
    if (n.rfind(q, 0) == 0) return 800 - static_cast<int>(n.size() - q.size());
    for (size_t i = 1; i < n.size(); ++i)
        if (!std::isalnum(static_cast<unsigned char>(n[i - 1])) && n.compare(i, q.size(), q) == 0) return 600 - static_cast<int>(i);
    const size_t sub = n.find(q);
    if (sub != std::string::npos) return 400 - static_cast<int>(sub);
    size_t qi = 0;
    for (char c : n) if (qi < q.size() && c == q[qi]) ++qi;
    return qi == q.size() ? 100 : 0;
}

struct AppEntry { std::string id; std::string name; };

inline std::vector<AppEntry> rank_apps(const std::string& query, const std::vector<AppEntry>& apps, size_t limit = 8) {
    std::vector<std::pair<int, size_t>> scored;
    for (size_t i = 0; i < apps.size(); ++i) { const int s = match_score(query, apps[i].name); if (s > 0) scored.push_back({s, i}); }
    std::stable_sort(scored.begin(), scored.end(), [&](auto& a, auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return detail::lower(apps[a.second].name) < detail::lower(apps[b.second].name);
    });
    std::vector<AppEntry> out;
    for (size_t i = 0; i < scored.size() && i < limit; ++i) out.push_back(apps[scored[i].second]);
    return out;
}

} // namespace wsm::runtime::hotkeys
