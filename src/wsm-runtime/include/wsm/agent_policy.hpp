// What AI agents (and scripts) may do to the Mac through WSM, and what they did (docs/agents.md).
//
//   runtime\config\agent.json           the switches, edited from the Manager (Developer > Agents)
//   runtime\logs\agent-activity.jsonl   one line per agent action; rotated to .1 at 1 MiB
//
// Every `wsm mcp` tool call is checked against the switches and logged. `wsm exec`, `wsm ui` and
// `wsm screenshot` are logged too (they are how a non-MCP agent drives the Mac), but only the MCP server is
// gated: the command line is the user's own tool, like ssh. An interactive `wsm` shell is not logged.
// Header only, standard C++ only, unit-tested in tests/wsm_agent_policy_tests.cpp.
#pragma once
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "wsm/mac_shell.hpp"   // utf8_clean
#include "wsm/mini_json.hpp"

namespace wsm::runtime::agent {

struct Permission { const char* key; const char* title; const char* detail; bool on_by_default; };
// The order is the Manager's.
inline const std::vector<Permission>& permissions() {
    static const std::vector<Permission> p = {
        {"mcp", "Agents can use the Mac", "Turns the whole MCP server on or off.", true},
        {"run", "Run commands", "Shell commands in macOS, as you.", true},
        {"files_read", "Read files", "Any file your Mac account can read.", true},
        {"files_write", "Write files", "Create and change files in your Mac account.", true},
        {"apps", "Open and quit apps", "List, open, show, hide and quit Mac apps.", true},
        {"ui", "See and use the screen", "Screenshots, the accessibility tree, clicks and typing.", true},
        {"clipboard", "Use the clipboard", "Read and set the Mac clipboard.", true},
        {"power", "Start and stop the Mac", "Start, rest and shut down macOS.", false},
        {"snapshots", "Take snapshots", "List snapshots and take new ones (never restore or delete).", false},
    };
    return p;
}
inline bool known_permission(const std::string& k) {
    for (const auto& p : permissions()) if (k == p.key) return true;
    return false;
}

struct Policy {
    std::vector<std::pair<std::string, bool>> on;   // every permission, in permissions() order
    Policy() { for (const auto& p : permissions()) on.emplace_back(p.key, p.on_by_default); }
    bool get(const std::string& k) const {
        for (const auto& [key, v] : on) if (key == k) return v;
        return false;
    }
    bool set(const std::string& k, bool v) {
        for (auto& [key, cur] : on) if (key == k) { cur = v; return true; }
        return false;
    }
    // A tool needs the server switch and its own.
    bool allows(const std::string& k) const { return get("mcp") && (k == "mcp" || get(k)); }
};

// Unknown keys and non-boolean values are ignored (the default stays); junk gives the defaults.
inline Policy parse_policy(const std::string& json) {
    Policy p;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return p;
    for (auto& [key, cur] : p.on) cur = v.boolean(key, cur);
    return p;
}
inline std::string policy_json(const Policy& p) {
    std::string o = "{";
    for (size_t i = 0; i < p.on.size(); ++i) o += (i ? "," : "") + mj::quote(p.on[i].first) + ":" + (p.on[i].second ? "true" : "false");
    return o + "}";
}
// A POST from the Manager: only the keys it names change. False for anything that isn't an object of known
// keys with boolean values (nothing changes then).
inline bool apply_update(Policy& p, const std::string& json) {
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.o.empty()) return false;
    for (const auto& [k, val] : v.o) if (!known_permission(k) || val.t != mj::Value::T::Bool) return false;
    for (const auto& [k, val] : v.o) p.set(k, val.b);
    return true;
}

inline Policy load_policy(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return Policy{};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return s.size() > 65536 ? Policy{} : parse_policy(s);
}
inline bool save_policy(const std::filesystem::path& file, const Policy& p) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto tmp = file;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << policy_json(p) << "\n";
        if (!f.flush()) return false;
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) { std::filesystem::remove(tmp, ec); return false; }
    return true;
}

// ---------------------------------------------------------------- the activity log
struct Activity {
    int64_t t = 0;          // unix ms
    std::string via;        // "mcp" or "cli"
    std::string tool;       // mac_run, exec, ui click, ...
    std::string summary;    // what, short
    bool ok = false;
    int64_t ms = 0;         // how long it took
    std::string client;     // the MCP client's name ("claude-code"), or ""
};

inline int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// One line of text, at most `max` bytes, never cut inside a UTF-8 character; control characters and runs of
// white space become one space.
inline std::string summarize(const std::string& s, size_t max = 200) {
    const std::string clean = macshell::utf8_clean(s);
    std::string o;
    bool space = false;
    for (unsigned char c : clean) {
        if (c < 0x20 || c == 0x7F || c == ' ') { space = !o.empty(); continue; }
        if (space) { o += ' '; space = false; }
        o += static_cast<char>(c);
    }
    if (o.size() <= max) return o;
    size_t cut = max >= 3 ? max - 3 : 0;
    while (cut > 0 && (static_cast<unsigned char>(o[cut]) & 0xC0) == 0x80) --cut;
    return o.substr(0, cut) + "...";
}

inline std::string activity_line(const Activity& a) {
    return "{\"t\":" + std::to_string(a.t) + ",\"via\":" + mj::quote(summarize(a.via, 16)) + ",\"tool\":" + mj::quote(summarize(a.tool, 48)) +
           ",\"summary\":" + mj::quote(summarize(a.summary)) + ",\"ok\":" + (a.ok ? "true" : "false") + ",\"ms\":" + std::to_string(a.ms) +
           ",\"client\":" + mj::quote(summarize(a.client, 64)) + "}";
}
inline bool parse_activity(const std::string& line, Activity& a) {
    mj::Value v;
    if (!mj::parse(line, v) || !v.is_obj() || v.str("tool").empty()) return false;
    a.t = static_cast<int64_t>(v.num("t", 0));
    a.via = v.str("via");
    a.tool = v.str("tool");
    a.summary = v.str("summary");
    a.ok = v.boolean("ok", false);
    a.ms = static_cast<int64_t>(v.num("ms", 0));
    a.client = v.str("client");
    return true;
}

constexpr uintmax_t kLogMax = 1024 * 1024;

inline bool append_activity(const std::filesystem::path& file, const Activity& a, uintmax_t max_bytes = kLogMax) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    const uintmax_t size = std::filesystem::file_size(file, ec);
    if (!ec && size >= max_bytes) {
        auto old = file;
        old += ".1";
        std::filesystem::remove(old, ec);
        std::filesystem::rename(file, old, ec);
    }
    std::ofstream f(file, std::ios::binary | std::ios::app);
    if (!f) return false;
    const std::string line = activity_line(a) + "\n";
    f.write(line.data(), static_cast<std::streamsize>(line.size()));   // one write: lines from two processes don't mix
    return static_cast<bool>(f.flush());
}

// The newest `n` entries, newest first (the current file, then the rotated one).
inline std::vector<Activity> recent_activity(const std::filesystem::path& file, size_t n) {
    std::vector<Activity> out;
    auto read = [&](const std::filesystem::path& p) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return;
        std::vector<Activity> all;
        std::string line;
        while (std::getline(f, line)) {
            Activity a;
            if (line.size() < 8192 && parse_activity(line, a)) all.push_back(std::move(a));
        }
        for (auto it = all.rbegin(); it != all.rend() && out.size() < n; ++it) out.push_back(std::move(*it));
    };
    read(file);
    if (out.size() < n) { auto old = file; old += ".1"; read(old); }
    return out;
}
inline std::string activity_json(const std::vector<Activity>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) o += (i ? "," : "") + activity_line(v[i]);
    return o + "]";
}

// The Manager's copy-and-paste line for Claude Code (other clients take the same command and argument).
inline std::string mcp_add_command(const std::string& wsm_exe) {
    return "claude mcp add wsm -- " + macshell::win_quote(wsm_exe) + " mcp";
}

}  // namespace wsm::runtime::agent
