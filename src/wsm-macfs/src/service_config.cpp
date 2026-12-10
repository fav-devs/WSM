#include "wsm/macfs/service_config.hpp"

#include <algorithm>
#include <cctype>

namespace wsm::macfs {

bool operator==(const FolderExport& a, const FolderExport& b) {
    return a.name == b.name && a.mac_path == b.mac_path && a.read_only == b.read_only;
}

namespace {
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
bool parse_bool(std::string_view v, bool& out) {
    if (v == "1" || v == "true" || v == "yes" || v == "on") { out = true; return true; }
    if (v == "0" || v == "false" || v == "no" || v == "off") { out = false; return true; }
    return false;
}
bool valid_export_name(std::string_view n) {
    if (n.empty() || n.size() >= 64 || n == "." || n == "..") return false;
    for (char c : n) if (c == '/' || c == '|' || c == '\n' || c == 0) return false;
    return true;
}
bool valid_user(std::string_view u) {
    if (u.size() > 64) return false;
    for (char c : u) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) return false;
    return true;
}
}  // namespace

std::string normalize_mount(std::string_view m) {
    m = trim(m);
    if (m.empty()) return {};
    auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    if ((m.size() == 1 && letter(m[0])) || (m.size() == 2 && letter(m[0]) && m[1] == ':') ||
        (m.size() == 3 && letter(m[0]) && m[1] == ':' && (m[2] == '\\' || m[2] == '/'))) {
        std::string r(1, static_cast<char>(std::toupper(static_cast<unsigned char>(m[0]))));
        if (r[0] < 'D') return {};   // A: B: C: are never offered
        return r + ":";
    }
    // A folder: must be absolute (X:\...); no trailing separator.
    if (m.size() < 4 || !letter(m[0]) || m[1] != ':' || (m[2] != '\\' && m[2] != '/')) return {};
    std::string r(m);
    while (r.size() > 3 && (r.back() == '\\' || r.back() == '/')) r.pop_back();
    if (r.find_first_of("*?\"<>|") != std::string::npos) return {};
    return r;
}

bool mount_is_drive(std::string_view n) { return n.size() == 2 && n[1] == ':'; }

ServiceConfig parse_service_config(std::string_view text, std::vector<std::string>& errors) {
    ServiceConfig c;
    // Strip a UTF-8 BOM (Notepad).
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        text.remove_prefix(3);
    size_t lineno = 0;
    while (!text.empty()) {
        ++lineno;
        size_t eol = text.find('\n');
        std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
        // A '#' starts a comment unless it is inside a folder path (folder lines keep '#' after the first '|').
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        auto err = [&](const std::string& m) { errors.push_back("line " + std::to_string(lineno) + ": " + m); };
        if (eq == std::string_view::npos) { err("no '='"); continue; }
        const std::string_view k = trim(line.substr(0, eq));
        std::string_view v = trim(line.substr(eq + 1));
        if (k != "folder") {
            const size_t h = v.find(" #");
            if (h != std::string_view::npos) v = trim(v.substr(0, h));
            if (!v.empty() && v[0] == '#') v = {};
        } else {
            // Paths may contain '#': the value ends at the last "|rw" or "|ro" that is followed by the end of the line,
            // a blank or a '#'; anything after it is a comment.
            for (size_t z = v.size(); z-- > 0;) {
                if (v[z] != '|' || z + 3 > v.size()) continue;
                const std::string_view acc = v.substr(z + 1, 2);
                const bool end = z + 3 == v.size() || v[z + 3] == ' ' || v[z + 3] == '\t' || v[z + 3] == '#';
                if ((acc == "rw" || acc == "ro") && end) { v = v.substr(0, z + 3); break; }
            }
        }
        bool b = false;
        if (k == "enabled" || k == "home" || k == "disk" || k == "read_only" || k == "hide_mac_files") {
            if (!parse_bool(v, b)) { err(std::string(k) + " must be 0 or 1"); continue; }
            if (k == "enabled") c.enabled = b;
            else if (k == "home") c.home = b;
            else if (k == "disk") c.disk = b;
            else if (k == "read_only") c.read_only = b;
            else c.hide_mac_files = b;
        } else if (k == "mount" || k == "letter") {
            const std::string m = normalize_mount(v);
            if (m.empty()) { err("mount must be a drive letter D: to Z: or an absolute folder"); continue; }
            c.mount = m;
        } else if (k == "user") {
            if (!valid_user(v)) { err("user must be a Mac short name"); continue; }
            c.user = std::string(v);
        } else if (k == "folder") {
            const size_t a = v.find('|'), z = v.rfind('|');
            if (a == std::string_view::npos || a == z) { err("folder needs Name|/path|rw or ro"); continue; }
            FolderExport f;
            f.name = std::string(trim(v.substr(0, a)));
            f.mac_path = std::string(trim(v.substr(a + 1, z - a - 1)));
            const std::string_view acc = trim(v.substr(z + 1));
            if (!valid_export_name(f.name)) { err("bad folder name"); continue; }
            if (f.mac_path.empty() || f.mac_path[0] != '/' || f.mac_path.size() >= 1024) { err("folder path must be an absolute Mac path"); continue; }
            if (acc != "rw" && acc != "ro") { err("folder access must be rw or ro"); continue; }
            f.read_only = acc == "ro";
            if (f.name == "Home" || f.name == "Macintosh HD" ||
                std::any_of(c.folders.begin(), c.folders.end(), [&](const FolderExport& o) { return o.name == f.name; })) {
                err("two folders are called " + f.name);
                continue;
            }
            if (c.folders.size() >= 14) { err("too many folders (at most 14)"); continue; }
            c.folders.push_back(std::move(f));
        } else {
            err("unknown setting '" + std::string(k) + "'");
        }
    }
    return c;
}

std::string guest_config_text(const ServiceConfig& c) {
    std::string s;
    s += "home="; s += c.home ? "1" : "0"; s += "\n";
    s += "disk="; s += c.disk ? "1" : "0"; s += "\n";
    s += "read_only="; s += c.read_only ? "1" : "0"; s += "\n";
    if (!c.user.empty()) { s += "user="; s += c.user; s += "\n"; }
    for (const auto& f : c.folders) {
        s += "folder="; s += f.name; s += "|"; s += f.mac_path; s += f.read_only ? "|ro\n" : "|rw\n";
    }
    return s;
}

std::vector<std::string> export_names(const ServiceConfig& c) {
    std::vector<std::string> v;
    if (c.home) v.push_back("Home");
    if (c.disk) v.push_back("Macintosh HD");
    for (const auto& f : c.folders) v.push_back(f.name);
    return v;
}

std::string format_service_config(const ServiceConfig& c) {
    std::string s = "# WSM: Mac files in Explorer (docs/mac-in-windows.md)\n";
    s += "enabled="; s += c.enabled ? "1\n" : "0\n";
    s += "mount=" + c.mount + "\n";
    s += "hide_mac_files="; s += c.hide_mac_files ? "1\n" : "0\n";
    s += guest_config_text(c);
    if (c.user.empty()) s += "user=\n";
    return s;
}

}  // namespace wsm::macfs
