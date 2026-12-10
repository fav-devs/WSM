#pragma once
// Mac files in Explorer (docs/mac-in-windows.md, "Contracts"): the pure parts of wsmd's /api/macfs endpoints.
// wsm-macfs.exe (WinFsp) runs next to wsmd, reads runtime\config\macfs.conf and writes runtime\state\macfs-status.json.
// Everything here only parses and checks text, so it is unit tested on any OS (tests/wsm_macfs_api_tests.cpp).
#include "wsm/mini_json.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime::macfs {

// The contract's defaults, used when macfs.conf is missing.
inline const char* default_config() {
    return "enabled=1\nmount=M:\nhome=1\ndisk=0\nread_only=0\nhide_mac_files=1\nuser=\n";
}

inline constexpr size_t kMaxConfigBytes = 16384;
inline constexpr size_t kMaxLineBytes = 1199;      // the Mac daemon refuses longer lines
inline constexpr int kMaxFolders = 30;              // the daemon serves 32 exports: Home, Macintosh HD and these
inline constexpr size_t kMaxNameBytes = 63;         // MACFS_EXPORT_NAME_MAX - 1
inline constexpr size_t kMaxMacPathBytes = 1023;
inline constexpr int64_t kStaleMs = 5000;           // an older status file means the service is not running

namespace detail {
inline std::string rtrim(std::string s) { while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back(); return s; }
inline std::string ltrim(const std::string& s) { size_t i = 0; while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i; return s.substr(i); }
inline bool has_ctrl(const std::string& s) { for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return true; return false; }
inline bool ieq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}
}  // namespace detail

// "X:" with a letter D to Z, or an absolute Windows folder such as C:\Users\Name\Mac (not a drive root).
inline bool valid_mount(const std::string& m) {
    if (m.size() == 2) return m[0] >= 'D' && m[0] <= 'Z' && m[1] == ':';
    if (m.size() < 4 || m.size() > 240) return false;
    const char d = m[0];
    if (!((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z')) || m[1] != ':' || m[2] != '\\') return false;
    if (m.find_first_not_of('\\', 3) == std::string::npos) return false;
    if (detail::has_ctrl(m) || m.find_first_of("/*?\"<>|", 3) != std::string::npos || m.find(':', 2) != std::string::npos) return false;
    return m.find("\\\\", 2) == std::string::npos;
}

// A name shown in Explorer: no / \ : * ? " < > |, no control characters, not "." or "..", no leading or trailing space,
// no trailing dot (Windows can't show those).
inline bool valid_folder_name(const std::string& n) {
    if (n.empty() || n.size() > kMaxNameBytes || n == "." || n == "..") return false;
    if (detail::has_ctrl(n) || n.find_first_of("/\\:*?\"<>|") != std::string::npos) return false;
    return n.front() != ' ' && n.back() != ' ' && n.back() != '.';
}

// Empty (whoever is logged in on the Mac) or a Mac short name.
inline bool valid_user(const std::string& u) {
    if (u.size() > 64) return false;
    for (char c : u)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

// Checks a whole macfs.conf against the contract. Empty err = ok. The text is saved as is (no rewriting), so the
// rules follow the strictest reader: keys are exact, values are what follows '=' up to the end of the line.
inline bool validate_config(const std::string& text, std::string& err) {
    err.clear();
    if (text.size() > kMaxConfigBytes) { err = "The settings are too large."; return false; }
    if (text.find('\0') != std::string::npos) { err = "The settings contain a NUL character."; return false; }
    bool home = true, disk = false;
    std::vector<std::string> names;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = detail::rtrim(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.size() > kMaxLineBytes) { err = "A line is too long."; return false; }
        const std::string probe = detail::ltrim(line);
        if (probe.empty() || probe[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { err = "A line has no setting: " + line.substr(0, 60); return false; }
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "enabled" || k == "home" || k == "disk" || k == "read_only" || k == "hide_mac_files") {
            if (v != "0" && v != "1") { err = k + " must be 0 or 1."; return false; }
            if (k == "home") home = v == "1";
            if (k == "disk") disk = v == "1";
        } else if (k == "mount") {
            if (!valid_mount(v)) { err = "mount must be a drive letter D: to Z: or a full Windows folder path such as C:\\Mac."; return false; }
        } else if (k == "user") {
            if (!valid_user(v)) { err = "user must be empty or a Mac short name (letters, digits, . _ -)."; return false; }
        } else if (k == "folder") {
            const size_t a = v.find('|'), b = v.rfind('|');
            if (a == std::string::npos || b == a) { err = "A Mac folder needs a name, a Mac path and rw or ro."; return false; }
            const std::string name = v.substr(0, a), mac = v.substr(a + 1, b - a - 1), mode = v.substr(b + 1);
            if (!valid_folder_name(name)) { err = "A folder name is empty, too long or uses one of \\ / : * ? \" < > |"; return false; }
            if (mac.empty() || mac[0] != '/' || mac.size() > kMaxMacPathBytes || detail::has_ctrl(mac)) { err = "The Mac path of " + name + " must start with /."; return false; }
            if (mode != "rw" && mode != "ro") { err = "The access of " + name + " must be rw or ro."; return false; }
            for (const auto& n : names) if (detail::ieq(n, name)) { err = "Two folders are called " + name + "."; return false; }
            names.push_back(name);
            if (static_cast<int>(names.size()) > kMaxFolders) { err = "Too many folders (at most 30)."; return false; }
        } else {
            err = "Unknown setting: " + k.substr(0, 40);
            return false;
        }
    }
    for (const auto& n : names) {
        if (home && detail::ieq(n, "Home")) { err = "\"Home\" is taken by the Mac home folder; pick another name."; return false; }
        if (disk && detail::ieq(n, "Macintosh HD")) { err = "\"Macintosh HD\" is taken by the whole Mac disk; pick another name."; return false; }
    }
    return true;
}

// What wsmd itself needs from macfs.conf (the rest is for the service and the Mac daemon). Last value wins.
struct Config { bool enabled = true; std::string mount = "M:"; };
inline Config parse_config(const std::string& text) {
    Config c;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        const std::string line = detail::rtrim(text.substr(pos, eol - pos));
        pos = eol + 1;
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "enabled") c.enabled = v != "0";
        else if (k == "mount" && valid_mount(v)) c.mount = v;
    }
    return c;
}

// The folder Explorer opens for a mount: "M:" -> "M:\", a folder stays as is.
inline std::string open_target(const std::string& mount) { return mount.size() == 2 ? mount + "\\" : mount; }

// vm.toml has a wsm-fs-pci device argument with rev=on (the reverse channel; docs/mac-in-windows.md, stage 2).
inline bool rev_device_on(const std::string& toml) {
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t eol = toml.find('\n', pos);
        if (eol == std::string::npos) eol = toml.size();
        const std::string line = detail::ltrim(toml.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == '#' || line.find("wsm-fs-pci") == std::string::npos) continue;
        for (size_t at = line.find("rev=on"); at != std::string::npos; at = line.find("rev=on", at + 1)) {
            const char before = at ? line[at - 1] : ',', after = at + 6 < line.size() ? line[at + 6] : '"';
            if ((before == ',' || before == '"') && (after == ',' || after == '"' || after == '\'' || after == ' ')) return true;
        }
    }
    return false;
}

// The service's status file. ok: one JSON object with a pid and updated_ms. raw: the object as written (trimmed).
struct Status {
    bool ok = false;
    uint32_t pid = 0;
    int64_t updated_ms = 0;
    std::string state, mount, error, raw;
    bool mounted = false;
};
inline Status parse_status(const std::string& text) {
    Status s;
    std::string t = detail::rtrim(text);
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
    mj::Value v;
    if (t.empty() || !mj::parse(t, v) || !v.is_obj()) return s;
    const double pid = v.num("pid", 0), upd = v.num("updated_ms", 0);
    if (pid <= 0 || pid > 4294967295.0 || upd <= 0) return s;
    s.ok = true;
    s.pid = static_cast<uint32_t>(pid);
    s.updated_ms = static_cast<int64_t>(upd);
    s.state = v.str("state");
    s.mount = v.str("mount");
    s.error = v.str("error");
    s.mounted = v.boolean("mounted", false);
    s.raw = t;
    return s;
}
// Written within the last 5 s (either way: the same clock, but a file copied from elsewhere must not count).
inline bool status_fresh(const Status& s, int64_t now_ms) {
    return s.ok && now_ms - s.updated_ms <= kStaleMs && s.updated_ms - now_ms <= kStaleMs;
}

// wsmd starts the service by itself once per VM run (a VM run = one QEMU pid) when macfs.conf says enabled=1.
// A failed start waits 30 s before the next try; Stop in WSM Manager keeps it stopped until the next VM run.
struct Autostart {
    uint32_t done_pid = 0;      // the VM run it was started (or stopped by the user) for
    int64_t next_ms = 0;        // no try before this (steady clock, ms)
    static constexpr int64_t kBackoffMs = 30000;
    bool due(bool wanted, bool running, uint32_t vm_pid, int64_t now_ms) const {
        return wanted && !running && vm_pid != 0 && vm_pid != done_pid && now_ms >= next_ms;
    }
    void started(bool ok, uint32_t vm_pid, int64_t now_ms) {
        if (ok) { done_pid = vm_pid; next_ms = 0; }
        else next_ms = now_ms + kBackoffMs;
    }
    void running_for(uint32_t vm_pid) { if (vm_pid) done_pid = vm_pid; }   // started by hand, or found running
    void stopped_by_user(uint32_t vm_pid) { if (vm_pid) done_pid = vm_pid; }
};

// wsm-macfs.exe exit codes (contract) as one line for WSM Manager.
inline std::string exit_message(unsigned long code) {
    switch (code) {
        case 0: return "The Mac files service stopped right away.";
        case 2: return "The Mac files service refused its command line (usage error). Reinstall it with install-macfs.ps1.";
        case 3: return "WinFsp is not installed. Install WinFsp from winfsp.dev, then press Start.";
        case 4: return "Another copy of the Mac files service is already running.";
        case 5: return "The drive could not be mounted. Pick another drive letter or an empty folder, then Save.";
        case 6: return "The Mac files settings are not valid. Check them and Save again.";
        default: return "The Mac files service exited with code " + std::to_string(code) + ".";
    }
}

}  // namespace wsm::runtime::macfs
