#pragma once
// Read-only developer tool status of the macOS runtime (Manager > Developer): Xcode, Command Line Tools, simulators and
// code signing identities. The guest script and its parsing are pure and tested; wsmd runs the script over ssh only while macOS is
// already running (it never starts it) and never returns key material: identities are a hash and a name.
#include <cctype>
#include <string>
#include <vector>

namespace wsm::runtime::devtools {

// One ssh round trip. Sections are cut at the "##NAME" lines. Everything here only reads.
inline const char* guest_script() {
    return "echo '##XCSEL'; xcode-select -p 2>&1; "
           "echo '##XCV'; xcodebuild -version 2>&1; "
           "echo '##CLT'; pkgutil --pkg-info=com.apple.pkg.CLTools_Executables 2>&1; "
           "echo '##SIMS'; xcrun simctl list devices available 2>&1; "
           "echo '##IDS'; security find-identity -v -p codesigning 2>&1; "
           "echo '##END'";
}

struct Xcode { bool installed = false; std::string version, build, path; };
struct Clt { bool installed = false; std::string version; };
struct Simulator { std::string name, runtime, state, udid; };
struct Identity { std::string hash, name; };
struct Report {
    Xcode xcode; Clt clt;
    std::vector<Simulator> simulators;
    std::vector<Identity> identities;
    bool xcode_select_ok = false;
};

inline std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0; while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}
inline std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> out; std::string cur;
    for (char c : s) { if (c == '\n') { out.push_back(cur); cur.clear(); } else if (c != '\r') cur += c; }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
// The text between "##NAME" and the next "##" line.
inline std::string section(const std::string& all, const std::string& name) {
    const std::string tag = "##" + name + "\n";
    size_t a = all.find(tag);
    if (a == std::string::npos) { const std::string crlf = "##" + name + "\r\n"; a = all.find(crlf); if (a == std::string::npos) return {}; a += crlf.size(); }
    else a += tag.size();
    const size_t b = all.find("##", a);
    return all.substr(a, b == std::string::npos ? std::string::npos : b - a);
}

// "/Applications/Xcode.app/Contents/Developer" (or CommandLineTools); empty on error output.
inline std::string parse_xcode_select(const std::string& out) {
    const std::string t = trim(out);
    if (t.empty() || t.rfind("xcode-select: error", 0) == 0 || t[0] != '/') return {};
    return lines_of(t)[0];
}
// "Xcode 15.4\nBuild version 15F31d". Command Line Tools only: "xcode-select: error: tool 'xcodebuild' requires Xcode".
inline Xcode parse_xcodebuild(const std::string& out, const std::string& select_path) {
    Xcode x; x.path = select_path;
    for (const auto& l : lines_of(out)) {
        if (l.rfind("Xcode ", 0) == 0) { x.version = trim(l.substr(6)); x.installed = true; }
        else if (l.rfind("Build version ", 0) == 0) x.build = trim(l.substr(14));
    }
    if (!x.installed) x.path.clear();
    return x;
}
// pkgutil --pkg-info: "version: 15.3.0.0.1.1708646388"; "No receipt for ..." when absent.
inline Clt parse_clt(const std::string& out) {
    Clt c;
    for (const auto& l : lines_of(out)) if (l.rfind("version: ", 0) == 0) { c.version = trim(l.substr(9)); c.installed = true; }
    return c;
}
// xcrun simctl list devices available:
//   == Devices ==
//   -- iOS 17.5 --
//       iPhone 15 (4A1B2C3D-0000-0000-0000-000000000001) (Shutdown)
inline std::vector<Simulator> parse_simulators(const std::string& out) {
    std::vector<Simulator> v; std::string runtime;
    for (const auto& l : lines_of(out)) {
        if (l.rfind("-- ", 0) == 0 && l.size() > 6 && l.compare(l.size() - 3, 3, " --") == 0) { runtime = l.substr(3, l.size() - 6); continue; }
        if (l.empty() || l[0] != ' ' || runtime.empty()) continue;
        const size_t close = l.rfind(')');
        const size_t open2 = close == std::string::npos || close == 0 ? std::string::npos : l.rfind('(', close - 1);   // the state
        if (close == std::string::npos || open2 == std::string::npos || open2 == 0) continue;
        const size_t close1 = l.rfind(')', open2);                                                                    // the udid
        const size_t open1 = close1 == std::string::npos || close1 == 0 ? std::string::npos : l.rfind('(', close1 - 1);
        if (close1 == std::string::npos || open1 == std::string::npos) continue;
        Simulator s; s.runtime = runtime; s.state = l.substr(open2 + 1, close - open2 - 1); s.udid = l.substr(open1 + 1, close1 - open1 - 1);
        s.name = trim(l.substr(0, open1));
        if (s.udid.size() == 36) v.push_back(std::move(s));
    }
    return v;
}
// security find-identity -v -p codesigning:   "  1) 0123456789ABCDEF0123456789ABCDEF01234567 \"Apple Development: A B (TEAMID)\""
inline std::vector<Identity> parse_identities(const std::string& out) {
    std::vector<Identity> v;
    for (const auto& l : lines_of(out)) {
        const size_t p = l.find(") ");
        if (p == std::string::npos || p > 4) continue;
        const std::string rest = l.substr(p + 2);
        if (rest.size() < 43 || rest[40] != ' ' || rest[41] != '"') continue;
        const std::string hash = rest.substr(0, 40);
        bool hex = true; for (char c : hash) hex = hex && std::isxdigit(static_cast<unsigned char>(c));
        const size_t q = rest.rfind('"');                       // the name may contain quotes itself
        if (q != std::string::npos && q < 42) continue;
        if (!hex || q == std::string::npos) continue;
        v.push_back({hash, rest.substr(42, q - 42)});
    }
    return v;
}
inline Report parse_report(const std::string& all) {
    Report r;
    const std::string sel = parse_xcode_select(section(all, "XCSEL"));
    r.xcode_select_ok = !sel.empty();
    r.xcode = parse_xcodebuild(section(all, "XCV"), sel);
    r.clt = parse_clt(section(all, "CLT"));
    r.simulators = parse_simulators(section(all, "SIMS"));
    r.identities = parse_identities(section(all, "IDS"));
    return r;
}

inline std::string json_str(const std::string& s) {
    std::string o = "\"";
    for (char c : s) { if (c == '"' || c == '\\') { o += '\\'; o += c; } else if (static_cast<unsigned char>(c) < 0x20) o += ' '; else o += c; }
    return o + "\"";
}
inline std::string report_json(const Report& r) {
    std::string j = "{\"xcode\":{\"installed\":" + std::string(r.xcode.installed ? "true" : "false") + ",\"version\":" + json_str(r.xcode.version) +
        ",\"build\":" + json_str(r.xcode.build) + ",\"path\":" + json_str(r.xcode.path) + "},\"clt\":{\"installed\":" + (r.clt.installed ? "true" : "false") +
        ",\"version\":" + json_str(r.clt.version) + "},\"simulators\":[";
    for (size_t i = 0; i < r.simulators.size(); ++i) {
        const auto& s = r.simulators[i];
        j += std::string(i ? "," : "") + "{\"name\":" + json_str(s.name) + ",\"runtime\":" + json_str(s.runtime) + ",\"state\":" + json_str(s.state) + "}";
    }
    j += "],\"identities\":[";
    for (size_t i = 0; i < r.identities.size(); ++i)
        j += std::string(i ? "," : "") + "{\"hash\":" + json_str(r.identities[i].hash) + ",\"name\":" + json_str(r.identities[i].name) + "}";
    return j + "]}";
}

// Arguments for `ssh` in the terminal the Manager opens: the user's `ssh wsm` alias when ~/.ssh/config has it, else the same connection spelled out.
inline std::string terminal_ssh_args(bool has_wsm_alias, const std::string& key_path, int port) {
    if (has_wsm_alias) return "ssh wsm";
    return "ssh -i \"" + key_path + "\" -p " + std::to_string(port) + " -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR wsm@127.0.0.1";
}
inline bool config_has_wsm_alias(const std::string& ssh_config_text) {
    for (const auto& l : lines_of(ssh_config_text)) {
        const std::string t = trim(l);
        if (t.size() > 5 && (t.rfind("Host ", 0) == 0 || t.rfind("host ", 0) == 0)) {
            size_t i = 5; while (i < t.size()) {
                size_t j = t.find(' ', i); const std::string w = t.substr(i, j == std::string::npos ? std::string::npos : j - i);
                if (w == "wsm") return true;
                if (j == std::string::npos) break; i = j + 1;
            }
        }
    }
    return false;
}

} // namespace wsm::runtime::devtools
