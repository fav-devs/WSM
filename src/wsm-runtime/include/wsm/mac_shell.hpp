// The Mac's command line from Windows, WSL style (docs/mac-shell.md): the pure part, no Win32, unit-tested on
// Linux in tests/wsm_mac_shell_tests.cpp.
//
//   wsm                      a login shell in macOS, in the Mac folder of the current Windows folder
//   wsm -- make test         one command; stdout/stderr stream back, the Mac's exit code is wsm's
//   wsm exec -c "a | b"      one shell line
//   wsm path C:\src\app      /Users/wsm/Windows/C/src/app (and back)
//
// Transport: OpenSSH to the runtime's forward (127.0.0.1:<ssh_port> -> macOS :22) with WSM's own key, never
// the user's ~/.ssh/config. The current Windows folder maps through the drive share (~/Windows/<letter>/...).
// The command runs in the user's login shell (-l), so PATH has Homebrew and the rest of ~/.zprofile.
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "wsm/companion_model.hpp"   // guest_to_windows_path
#include "wsm/mini_json.hpp"

namespace wsm::runtime::macshell {

// Exit codes of the agent-facing verbs (docs/mac-shell.md). `wsm exec` returns the Mac command's own code;
// 255 is OpenSSH's "could not connect", which wsm also uses when macOS could not be reached at all.
enum Exit : int { kOk = 0, kFailed = 1, kUsage = 2, kNotRunning = 3, kRefused = 4, kNoDaemon = 5, kTimeout = 124, kNoMac = 255 };

struct Target {
    std::string user = "wsm";
    std::string host = "127.0.0.1";
    int port = 2222;
    std::string key;           // runtime\config\guest\id_ed25519
    std::string known_hosts;   // runtime\config\guest\known_hosts (WSM's own, never the user's)
};

// ---------------------------------------------------------------- quoting
inline bool shell_safe(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s)
        if (!(std::isalnum(c) || std::string("_@%+=:,./-").find(static_cast<char>(c)) != std::string::npos)) return false;
    return true;
}
// POSIX single quotes: 'it'\''s'.
inline std::string sh_quote(const std::string& s) {
    std::string o = "'";
    for (char c : s) { if (c == '\'') o += "'\\''"; else o += c; }
    return o + "'";
}
inline std::string sh_word(const std::string& s) { return shell_safe(s) ? s : sh_quote(s); }
// argv as one shell line that runs exactly these words.
inline std::string join_args(const std::vector<std::string>& args) {
    std::string o;
    for (size_t i = 0; i < args.size(); ++i) o += (i ? " " : "") + sh_word(args[i]);
    return o;
}

// One argument of a Windows command line, as CommandLineToArgvW and the MSVC runtime read it back.
inline std::string win_quote(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
    std::string o = "\"";
    size_t bs = 0;
    for (char c : a) {
        if (c == '\\') { ++bs; continue; }
        if (c == '"') { o.append(bs * 2 + 1, '\\'); o += '"'; }
        else { o.append(bs, '\\'); o += c; }
        bs = 0;
    }
    o.append(bs * 2, '\\');
    return o + "\"";
}
inline std::string win_command_line(const std::vector<std::string>& argv) {
    std::string o;
    for (size_t i = 0; i < argv.size(); ++i) o += (i ? " " : "") + win_quote(argv[i]);
    return o;
}

// ---------------------------------------------------------------- paths
inline bool is_windows_path(const std::string& p) {
    return p.size() >= 2 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':';
}
// "C:\src\app" -> "Windows/C/src/app" (relative to the Mac home). "" for anything not on a drive letter
// (UNC shares, relative paths). The \\?\ prefix is accepted. ".." components are refused.
inline std::string home_relative_dir(std::string win) {
    if (win.rfind("\\\\?\\", 0) == 0) win = win.substr(4);
    if (!is_windows_path(win) || win.size() > 4096) return {};
    std::string out = "Windows/" + std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(win[0]))));
    std::string comp;
    auto flush = [&]() -> bool {
        if (comp == "..") return false;
        if (!comp.empty() && comp != ".") out += "/" + comp;
        comp.clear();
        return true;
    };
    for (size_t i = 2; i < win.size(); ++i) {
        const char c = win[i];
        if (c == '\\' || c == '/') { if (!flush()) return {}; }
        else if (static_cast<unsigned char>(c) < 0x20) return {};
        else comp += c;
    }
    if (!flush()) return {};
    return out;
}
inline std::string mac_home(const std::string& user) { return "/Users/" + user; }
// `wsm path C:\x` -> "/Users/wsm/Windows/C/x".
inline std::string to_mac_path(const std::string& win, const std::string& user) {
    const std::string rel = home_relative_dir(win);
    return rel.empty() ? std::string() : mac_home(user) + "/" + rel;
}
// `wsm path /Users/wsm/Windows/C/x` (or ~/Windows/C/x) -> "C:\x". False for a path that isn't on a shared drive.
inline bool to_windows_path(std::string mac, const std::string& user, std::string& win) {
    if (mac.rfind("~/", 0) == 0) mac = mac_home(user) + mac.substr(1);
    return companion::guest_to_windows_path(mac, mac_home(user) + "/Windows", win);
}

// ---------------------------------------------------------------- environment (WSMENV, like WSLENV)
struct EnvVar { std::string name, value; };
inline bool env_name_ok(const std::string& n) {
    if (n.empty() || n.size() > 128 || std::isdigit(static_cast<unsigned char>(n[0]))) return false;
    for (unsigned char c : n) if (!(std::isalnum(c) || c == '_')) return false;
    return true;
}
// "GOPATH/p:TOKEN:PATHS/l": the named Windows variables go to the Mac command. /p translates one Windows path,
// /l a ;-separated list (to :-separated). Names that are unset or not valid are skipped.
inline std::vector<EnvVar> wsmenv(const std::string& spec, const std::function<std::optional<std::string>(const std::string&)>& get,
                                  const std::string& user) {
    std::vector<EnvVar> out;
    size_t i = 0;
    while (i <= spec.size()) {
        size_t j = spec.find(':', i);
        if (j == std::string::npos) j = spec.size();
        std::string item = spec.substr(i, j - i), flags;
        if (const size_t s = item.find('/'); s != std::string::npos) { flags = item.substr(s + 1); item = item.substr(0, s); }
        if (env_name_ok(item) && std::none_of(out.begin(), out.end(), [&](const EnvVar& e) { return e.name == item; })) {
            if (auto v = get(item)) {
                std::string value = *v;
                if (flags.find('p') != std::string::npos) {
                    const std::string m = to_mac_path(value, user);
                    if (!m.empty()) value = m;
                } else if (flags.find('l') != std::string::npos) {
                    std::string list;
                    size_t a = 0;
                    while (a <= value.size()) {
                        size_t b = value.find(';', a);
                        if (b == std::string::npos) b = value.size();
                        const std::string part = value.substr(a, b - a);
                        if (!part.empty()) { const std::string m = to_mac_path(part, user); list += (list.empty() ? "" : ":") + (m.empty() ? part : m); }
                        a = b + 1;
                    }
                    value = list;
                }
                out.push_back({item, value});
            }
        }
        i = j + 1;
    }
    return out;
}

// ---------------------------------------------------------------- the remote command
struct Request {
    bool shell = false;              // an interactive login shell; else one command
    std::vector<std::string> argv;   // the command's words (exec)
    std::string script;              // or one shell line (exec -c)
    std::string win_cwd;             // the Windows folder wsm runs in
    std::string cd;                  // --cd: a Mac path (~ allowed) or a Windows path
    bool home = false;               // --home / --no-cd: start in the Mac home
    std::vector<EnvVar> env;
};

// The string handed to ssh: sshd runs it with the user's login shell (-c), so it is plain POSIX sh.
inline std::string remote_command(const Request& r) {
    std::string o;
    if (!r.home) {
        const std::string target = r.cd.empty() ? r.win_cwd : r.cd;
        const bool from_windows = r.cd.empty() ? !target.empty() : (is_windows_path(target) || target.rfind("\\\\", 0) == 0);
        if (from_windows) {
            const std::string rel = home_relative_dir(target);
            // The folder wsm was started in falls back to the home folder with a note; an explicit --cd that
            // can't be reached refuses to run (a command in the wrong folder could do damage).
            // printf, not echo: the message holds a Windows path with backslashes.
            const std::string warn = r.cd.empty()
                ? "printf '%s\\n' " + sh_quote("wsm: " + target + " is not on a drive shared with the Mac; starting in ~") + " >&2; cd"
                : "printf '%s\\n' " + sh_quote("wsm: " + target + " is not on a drive shared with the Mac") + " >&2; exit 1";
            if (rel.empty()) o += warn + "; ";
            else o += "cd \"$HOME\"/" + sh_quote(rel) + " 2>/dev/null || { " + warn + "; }; ";
        } else if (!r.cd.empty()) {
            // An explicit Mac folder must exist: a command in the wrong folder could do damage.
            if (r.cd == "~") o += "cd || exit 1; ";
            else if (r.cd.rfind("~/", 0) == 0) o += "cd \"$HOME\"/" + sh_quote(r.cd.substr(2)) + " || exit 1; ";
            else o += "cd -- " + sh_quote(r.cd) + " || exit 1; ";
        }
    }
    for (const auto& e : r.env) if (env_name_ok(e.name)) o += "export " + e.name + "=" + sh_quote(e.value) + "; ";
    if (r.shell) return o + "exec \"${SHELL:-/bin/zsh}\" -l";
    const std::string line = r.script.empty() ? join_args(r.argv) : r.script;
    return o + "exec \"${SHELL:-/bin/zsh}\" -lc " + sh_quote(line);
}

// ---------------------------------------------------------------- ssh
// Windows OpenSSH reads -o values with its own word splitting: forward slashes, and quotes around a path.
inline std::string ssh_path(std::string p) { std::replace(p.begin(), p.end(), '\\', '/'); return p; }
// batch: never ask for a password or a host key (scripts and agents); tty: a terminal for interactive programs.
inline std::vector<std::string> ssh_args(const Target& t, bool tty, bool batch, const std::string& remote, int connect_timeout_s = 10) {
    std::vector<std::string> a = {"-i", ssh_path(t.key), "-p", std::to_string(t.port),
                                  "-o", "IdentitiesOnly=yes",
                                  "-o", "StrictHostKeyChecking=accept-new",
                                  "-o", "UserKnownHostsFile=\"" + ssh_path(t.known_hosts) + "\"",
                                  "-o", "GlobalKnownHostsFile=none",
                                  "-o", "LogLevel=ERROR",
                                  "-o", "ConnectTimeout=" + std::to_string(connect_timeout_s),
                                  "-o", "ServerAliveInterval=15",
                                  "-o", "ServerAliveCountMax=4"};
    if (batch) { a.push_back("-o"); a.push_back("BatchMode=yes"); }
    a.push_back(tty ? "-tt" : "-T");
    a.push_back(t.user + "@" + t.host);
    a.push_back(remote);
    return a;
}

// ---------------------------------------------------------------- runtime state (GET /api/vm/status)
struct VmStatus {
    bool ok = false;               // the answer parsed
    std::string state;             // not_installed stopped starting ready paused stopping waiting_for_guest setup_attention
    bool guest_connected = false;
    int64_t pid = 0, uptime_ms = 0;
    int vcpus = 0, ram_mb = 0, working_set_mb = 0;
    // The Mac's watchdog (docs/guest-watchdog.md), when it has reported: level ok|warn|alert and one line.
    std::string watchdog_level, watchdog_summary;
    int64_t watchdog_age_ms = -1;   // -1: no report
    bool watchdog_stale = false;
};
inline VmStatus parse_status(const std::string& json) {
    VmStatus s;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return s;
    s.state = v.str("state");
    s.ok = !s.state.empty();
    s.guest_connected = v.boolean("guest_connected", false);
    s.pid = static_cast<int64_t>(v.num("pid", 0));
    s.uptime_ms = static_cast<int64_t>(v.num("uptime_ms", 0));
    s.vcpus = static_cast<int>(v.num("vcpus", 0));
    s.ram_mb = static_cast<int>(v.num("ram_mb", 0));
    s.working_set_mb = static_cast<int>(v.num("working_set_mb", 0));
    if (const mj::Value* w = v.get("watchdog"); w && w->is_obj()) {
        s.watchdog_level = w->str("level");
        s.watchdog_summary = w->str("summary");
        s.watchdog_age_ms = static_cast<int64_t>(w->num("age_ms", 0));
        s.watchdog_stale = w->boolean("stale", false);
        if (s.watchdog_level.empty()) s.watchdog_age_ms = -1;
    }
    return s;
}
// Ready for commands: macOS up and WSM's helper inside it connected (so the user session and network are up).
inline bool ready(const VmStatus& s) { return s.state == "ready" && s.guest_connected; }

enum class Step { Ready, Start, Wait, Fail };
// What `wsm wait --start` (and every exec) does next.
inline Step next_step(const VmStatus& s, std::string& why) {
    why.clear();
    if (!s.ok) { why = "WSM's background service gave no status."; return Step::Fail; }
    if (ready(s)) return Step::Ready;
    if (s.state == "not_installed") { why = "macOS isn't set up yet. Open WSM to set it up."; return Step::Fail; }
    if (s.state == "setup_attention") { why = "macOS setup needs you. Open WSM."; return Step::Fail; }
    if (s.state == "stopped" || s.state == "paused") return Step::Start;
    return Step::Wait;   // starting, stopping, waiting_for_guest, ready without the helper yet
}

inline std::string status_json(const VmStatus& s, int ssh_port) {
    return "{\"state\":" + mj::quote(s.state) + ",\"ready\":" + (ready(s) ? "true" : "false") +
           ",\"guest_connected\":" + (s.guest_connected ? "true" : "false") + ",\"pid\":" + std::to_string(s.pid) +
           ",\"uptime_ms\":" + std::to_string(s.uptime_ms) + ",\"vcpus\":" + std::to_string(s.vcpus) +
           ",\"ram_mb\":" + std::to_string(s.ram_mb) + ",\"working_set_mb\":" + std::to_string(s.working_set_mb) +
           ",\"ssh_port\":" + std::to_string(ssh_port) + ",\"watchdog\":" +
           (s.watchdog_age_ms < 0 ? std::string("null")
                                  : "{\"level\":" + mj::quote(s.watchdog_level) + ",\"summary\":" + mj::quote(s.watchdog_summary) +
                                        ",\"age_s\":" + std::to_string(s.watchdog_age_ms / 1000) + ",\"stale\":" +
                                        (s.watchdog_stale ? "true" : "false") + "}") +
           "}";
}
inline std::string status_text(const VmStatus& s) {
    static const std::pair<const char*, const char*> names[] = {
        {"ready", "Running"}, {"paused", "Resting (paused)"}, {"stopped", "Shut down"}, {"starting", "Starting"},
        {"stopping", "Shutting down"}, {"waiting_for_guest", "Starting (waiting for macOS)"},
        {"setup_attention", "Setup needs you"}, {"not_installed", "Not set up"}};
    std::string t = s.state;
    for (const auto& [k, v] : names) if (s.state == k) t = v;
    if (s.state == "ready" && !s.guest_connected) t = "Starting (waiting for macOS)";
    std::string o = "macOS: " + t;
    if (s.vcpus > 0) o += "\nSize:  " + std::to_string(s.vcpus) + " CPUs, " + std::to_string(s.ram_mb / 1024) + " GB";
    if (s.uptime_ms > 0 && (s.state == "ready" || s.state == "paused")) o += "\nUp:    " + std::to_string(s.uptime_ms / 60000) + " min";
    // "Mac:   ok: load 1.2 on 8 CPUs" / "Mac:   ALERT crash loop: ..." (wsmg watchdog status in the Mac has the rest)
    if (s.watchdog_age_ms >= 0 && !s.watchdog_summary.empty()) {
        std::string lv = s.watchdog_level == "alert" ? "ALERT " : s.watchdog_level == "warn" ? "WARN " : "";
        o += "\nMac:   " + lv + s.watchdog_summary;
        if (s.watchdog_stale) o += " (" + std::to_string(s.watchdog_age_ms / 60000) + " min old)";
    }
    return o;
}

// ---------------------------------------------------------------- Windows Terminal (a JSON fragment)
// %LOCALAPPDATA%\Microsoft\Windows Terminal\Fragments\WSM\wsm.json adds "macOS" to the new-tab menu, like a WSL
// distribution. The GUID is fixed so the user's own tweaks to the profile (font, colors) stay attached to it.
// icon "" leaves the icon out (Windows Terminal shows its default).
constexpr const char* kTerminalProfileGuid = "{3f8a5c2e-9b14-4d6a-8e07-5a1c3b9d2f60}";
inline std::string terminal_fragment(const std::string& wsm_exe, const std::string& icon) {
    return std::string("{\n  \"$help\": \"https://aka.ms/terminal-documentation\",\n  \"profiles\": [\n    {\n") +
           "      \"guid\": " + mj::quote(kTerminalProfileGuid) + ",\n" +
           "      \"name\": \"macOS\",\n" +
           "      \"commandline\": " + mj::quote(win_quote(wsm_exe) + " shell --home") + ",\n" +
           (icon.empty() ? std::string() : "      \"icon\": " + mj::quote(icon) + ",\n") +
           "      \"tabTitle\": \"macOS\",\n" +
           "      \"hidden\": false\n    }\n  ]\n}\n";
}

// ---------------------------------------------------------------- text from the Mac
// Valid UTF-8 for JSON (MCP clients refuse anything else): bad bytes become U+FFFD.
inline std::string utf8_clean(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        bool good = n > 0 && i + n <= s.size();
        for (size_t k = 1; good && k < n; ++k) good = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (good && n > 1) {   // no overlong forms, no surrogates, nothing past U+10FFFF
            uint32_t cp = n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
            for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
            good = (n == 2 && cp >= 0x80) || (n == 3 && cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) || (n == 4 && cp >= 0x10000 && cp <= 0x10FFFF);
        }
        if (good) { o.append(s, i, n); i += n; }
        else { o += "\xEF\xBF\xBD"; ++i; }
    }
    return o;
}
inline bool valid_utf8(const std::string& s) { return utf8_clean(s) == s; }

}  // namespace wsm::runtime::macshell
