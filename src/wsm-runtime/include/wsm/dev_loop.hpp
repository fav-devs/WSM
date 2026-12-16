// `wsm dev <project>`: a fast JavaScript loop for React Native / Expo apps (docs/wsm-dev.md). This header is the pure
// part, no Win32, unit-tested on Linux in tests/wsm_dev_loop_tests.cpp; src/wsm-runtime/src/dev_cli.inc is the plumbing
// and src/wsm-guest/dev/wsm-dev.mjs is the Mac side.
//
//   1. the dev client in the simulator: kept when its native fingerprint is current, else a recorded build with the
//      current fingerprint is installed, else macbuild builds one (the ~24-minute path, only when native code changed)
//   2. Metro where it reloads fastest: on Windows (the simulator reaches it at 10.0.2.2, QEMU's address for this PC's
//      loopback) or in the Mac on the synced copy. `wsm dev bench` measures both on this PC and the faster one is used
//   3. the app opened in the simulator and kept running; the Mac is held awake (POST /api/vm/busy) while the loop runs
//   4. a status line, reconnection after the Mac rests or the connection drops, and a rebuild when native files change
#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "wsm/guest_tool.hpp"
#include "wsm/mac_shell.hpp"
#include "wsm/mini_json.hpp"

namespace wsm::runtime::devloop {

// ---------------------------------------------------------------- the command line

enum class Metro { Auto, Windows, Mac };
inline const char* metro_name(Metro m) { return m == Metro::Windows ? "windows" : m == Metro::Mac ? "mac" : "auto"; }

struct Options {
    std::string verb = "run";      // run | bench
    std::string project;           // the name macbuild knows it by
    std::string src;               // --src: the Windows folder (default: the current folder when it holds package.json)
    std::string mac_dir;           // --mac-dir: the Mac copy (default: macbuild's path for the project, else ~/build/<name>)
    std::string profile;           // --profile: the eas.json simulator profile (default: a development-client one)
    std::string simulator;         // --simulator: a name or UDID
    std::string bench_file;        // bench --file: the file to touch
    Metro metro = Metro::Auto;     // --metro windows|mac
    int port = 8081;               // --port: the first port to try
    int runs = 12;                 // bench --runs
    bool open = true;              // --no-open: don't open the app
    bool rebuild = true;           // --no-rebuild: when native code changes, say so but don't build
    bool build = false;            // --build: build the dev client even if one with this fingerprint exists
    bool prune = false;            // --prune: delete files that only the Mac copy has (after a confirmation in the plumbing)
    bool sync = true;              // --no-sync: the project only exists in the Mac
};

inline bool valid_project(const std::string& n) {
    if (n.empty() || n.size() > 100 || !std::isalnum(static_cast<unsigned char>(n[0]))) return false;
    return std::all_of(n.begin(), n.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-'; });
}

// A project name from a Windows folder name (C:\src\My App -> My-App), for `wsm dev` run without one.
inline std::string name_from_folder(const std::string& folder) {
    std::string f = folder;
    while (!f.empty() && (f.back() == '\\' || f.back() == '/')) f.pop_back();
    const size_t s = f.find_last_of("\\/");
    std::string base = s == std::string::npos ? f : f.substr(s + 1);
    if (base.empty() || base.back() == ':') return {};   // a drive's root
    std::string out;
    for (unsigned char c : base) out += (std::isalnum(c) || c == '.' || c == '_' || c == '-') ? static_cast<char>(c) : '-';
    while (!out.empty() && !std::isalnum(static_cast<unsigned char>(out[0]))) out.erase(0, 1);
    return valid_project(out) ? out : std::string();
}

inline const char* usage() {
    return "usage: wsm dev [PROJECT] [--src DIR] [--mac-dir DIR] [--metro windows|mac] [--port N] [--profile NAME]\n"
           "               [--simulator NAME|UDID] [--build] [--no-rebuild] [--no-open] [--no-sync] [--prune]\n"
           "       wsm dev bench [PROJECT] [--src DIR] [--runs N] [--file REL] [--port N]\n";
}

inline bool parse_args(const std::vector<std::string>& a, Options& o, std::string& err) {
    size_t i = 0;
    if (!a.empty() && a[0] == "bench") { o.verb = "bench"; i = 1; }
    auto num = [&](const std::string& s, int lo, int hi, int& out) {
        char* end = nullptr;
        const long v = std::strtol(s.c_str(), &end, 10);
        if (s.empty() || !end || *end || v < lo || v > hi) return false;
        out = static_cast<int>(v);
        return true;
    };
    for (; i < a.size(); ++i) {
        const std::string& x = a[i];
        const bool has_value = i + 1 < a.size();
        if (x == "--src" && has_value) o.src = a[++i];
        else if (x == "--mac-dir" && has_value) o.mac_dir = a[++i];
        else if (x == "--profile" && has_value) o.profile = a[++i];
        else if (x == "--simulator" && has_value) o.simulator = a[++i];
        else if (x == "--file" && has_value && o.verb == "bench") o.bench_file = a[++i];
        else if (x == "--metro" && has_value) {
            const std::string m = a[++i];
            if (m == "windows" || m == "win") o.metro = Metro::Windows;
            else if (m == "mac") o.metro = Metro::Mac;
            else if (m == "auto") o.metro = Metro::Auto;
            else { err = "--metro is windows, mac or auto"; return false; }
        } else if (x == "--port" && has_value) { if (!num(a[++i], 1024, 65000, o.port)) { err = "--port is 1024..65000"; return false; } }
        else if (x == "--runs" && has_value && o.verb == "bench") { if (!num(a[++i], 3, 200, o.runs)) { err = "--runs is 3..200"; return false; } }
        else if (x == "--no-open") o.open = false;
        else if (x == "--no-rebuild") o.rebuild = false;
        else if (x == "--build") o.build = true;
        else if (x == "--prune") o.prune = true;
        else if (x == "--no-sync") o.sync = false;
        else if (!x.empty() && x[0] == '-') { err = "unknown option " + x; return false; }
        else if (o.project.empty()) o.project = x;
        else { err = "unexpected " + x; return false; }
    }
    if (!o.project.empty() && !valid_project(o.project)) {
        err = "a project name is letters, digits, '.', '_' and '-', starting with a letter or digit";
        return false;
    }
    if (!o.sync && o.metro == Metro::Windows) { err = "--metro windows needs the Windows folder (it can't go with --no-sync)"; return false; }
    if (o.verb == "bench" && !o.sync) { err = "bench compares both places, so it needs the Windows folder"; return false; }
    return true;
}

// ---------------------------------------------------------------- what is synced to the Mac copy

// Never synced: other machines' dependencies and build output, version control, editors' temp files. Each side keeps
// its own node_modules (Windows' has Windows binaries). Rules are sent to the Mac helper as "I <kind> <value>" lines, so
// both sides apply exactly the same list. A .wsmignore in the project adds lines: "name" (a folder or file name
// anywhere), "dir/sub" (a path from the project root), "*.ext" (a suffix).
struct Rule { std::string kind, value; };   // kind: seg | path | suffix | prefix
inline std::vector<Rule> default_rules() {
    std::vector<Rule> r;
    for (const char* s : {"node_modules", ".git", ".hg", ".svn", ".expo", ".expo-shared", ".turbo", ".next", ".cache", ".parcel-cache",
                          ".gradle", ".cxx", ".idea", ".vs", "Pods", "DerivedData", "xcuserdata", "coverage", "web-build", ".DS_Store",
                          "Thumbs.db", "desktop.ini", "__pycache__", ".wsmdev"})
        r.push_back({"seg", s});
    for (const char* p : {"dist", "build", "ios/build", "android/build", "android/app/build", "android/.kotlin"}) r.push_back({"path", p});
    for (const char* s : {".swp", ".swo", "~", ".tmp", "___jb_tmp___", "___jb_old___", ".crdownload", ".wsmdev-bench.bak"}) r.push_back({"suffix", s});
    for (const char* s : {".#", "~$"}) r.push_back({"prefix", s});
    return r;
}
inline std::vector<Rule> parse_wsmignore(const std::string& text) {
    std::vector<Rule> r;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string l = text.substr(pos, e - pos);
        pos = e + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t' || l.back() == '/')) l.pop_back();
        while (!l.empty() && (l[0] == ' ' || l[0] == '\t' || l[0] == '/')) l.erase(0, 1);
        if (l.empty() || l[0] == '#' || l.find("..") != std::string::npos || l.find('\\') != std::string::npos) continue;
        if (l.size() > 2 && l[0] == '*' && l[1] == '.' && l.find_first_of("*/", 1) == std::string::npos) r.push_back({"suffix", l.substr(1)});
        else if (l.find('*') != std::string::npos) continue;   // other globs: not supported, ignored rather than guessed
        else if (l.find('/') != std::string::npos) r.push_back({"path", l});
        else r.push_back({"seg", l});
    }
    return r;
}
// rel: '/'-separated, relative to the project.
inline bool ignored(const std::vector<Rule>& rules, const std::string& rel) {
    const size_t slash = rel.find_last_of('/');
    const std::string base = slash == std::string::npos ? rel : rel.substr(slash + 1);
    for (const auto& r : rules) {
        if (r.kind == "seg") {
            size_t p = 0;
            while (p <= rel.size()) {
                size_t e = rel.find('/', p);
                if (e == std::string::npos) e = rel.size();
                if (rel.compare(p, e - p, r.value) == 0 && e - p == r.value.size()) return true;
                p = e + 1;
            }
        } else if (r.kind == "path") {
            if (rel == r.value || (rel.size() > r.value.size() && rel.compare(0, r.value.size(), r.value) == 0 && rel[r.value.size()] == '/')) return true;
        } else if (r.kind == "suffix") {
            if (base.size() >= r.value.size() && base.compare(base.size() - r.value.size(), r.value.size(), r.value) == 0) return true;
        } else if (r.kind == "prefix") {
            if (base.compare(0, r.value.size(), r.value) == 0) return true;
        }
    }
    return false;
}
// A path Windows may send: relative, no "." or ".." parts, no newline (the protocol is line based).
inline bool safe_rel(const std::string& rel) {
    if (rel.empty() || rel.size() > 4096 || rel[0] == '/' || rel.find_first_of("\\\n\r") != std::string::npos || rel.find('\0') != std::string::npos) return false;
    size_t p = 0;
    while (p <= rel.size()) {
        size_t e = rel.find('/', p);
        if (e == std::string::npos) e = rel.size();
        const std::string s = rel.substr(p, e - p);
        if (s.empty() || s == "." || s == "..") return false;
        p = e + 1;
    }
    return true;
}

// ---------------------------------------------------------------- what a change means

// Files whose change can change the native fingerprint (@expo/fingerprint hashes the native folders, the config and
// config plugins, package.json and the autolinked native modules): the dev client may need a new build.
inline bool native_sensitive(const std::string& rel) {
    static const char* const files[] = {"package.json", "package-lock.json", "yarn.lock", "pnpm-lock.yaml", "bun.lockb", "bun.lock",
                                        "app.json", "app.config.js", "app.config.ts", "app.config.mjs", "app.config.cjs", "app.config.json",
                                        "eas.json", ".fingerprintignore", "fingerprint.config.js", "Podfile", "Podfile.lock"};
    for (const char* f : files) if (rel == f) return true;
    for (const char* d : {"ios/", "android/", "patches/", "plugins/", "modules/", "targets/"}) if (rel.rfind(d, 0) == 0) return true;
    return false;
}
// The Mac copy's node_modules must be installed again before the fingerprint means anything.
inline bool deps_sensitive(const std::string& rel) {
    for (const char* f : {"package.json", "package-lock.json", "yarn.lock", "pnpm-lock.yaml", "bun.lockb", "bun.lock"}) if (rel == f) return true;
    return rel.rfind("patches/", 0) == 0;
}
// Metro reads these once at start: a change needs a restart (and Babel's, a clean cache).
inline bool metro_restart(const std::string& rel) {
    for (const char* f : {"metro.config.js", "metro.config.cjs", "metro.config.mjs", "metro.config.ts", "babel.config.js", "babel.config.cjs",
                          ".babelrc", ".babelrc.js"})
        if (rel == f) return true;
    return false;
}
struct ChangeKinds { size_t files = 0; bool native = false, deps = false, metro = false; };
inline ChangeKinds classify(const std::vector<std::string>& rels) {
    ChangeKinds k;
    for (const auto& r : rels) {
        ++k.files;
        k.native = k.native || native_sensitive(r);
        k.deps = k.deps || deps_sensitive(r);
        k.metro = k.metro || metro_restart(r);
    }
    return k;
}

// ---------------------------------------------------------------- the dev client: keep, install or build

struct Probe {   // the Mac helper's "probe" answer
    bool ok = false;
    std::string error, dir, profile, profile_error, fingerprint, fingerprint_source, artifact, macbuild, registered;
    bool exists = false, package_json = false, eas_json = false, expo_cli = false;
    bool deps_present = false, deps_current = false;
    std::string sim_udid, sim_name, sim_state, sim_error;
    std::string installed_fingerprint, installed_udid, installed_bundle;
    bool installed_on_sim = false;
};
inline Probe parse_probe(const std::string& json) {
    Probe p;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) { p.error = "the Mac helper gave an unreadable answer"; return p; }
    p.ok = v.boolean("ok", false);
    p.error = v.str("error");
    p.dir = v.str("dir");
    p.exists = v.boolean("exists", false);
    p.package_json = v.boolean("packageJson", false);
    p.eas_json = v.boolean("easJson", false);
    p.expo_cli = v.boolean("expoCli", false);
    p.profile = v.str("profile");
    p.profile_error = v.str("profileError");
    p.fingerprint = v.str("fingerprint");
    p.fingerprint_source = v.str("fingerprintSource");
    p.artifact = v.str("artifact");
    p.macbuild = v.str("macbuild");
    p.registered = v.str("registered");
    p.sim_error = v.str("simulatorError");
    if (const auto* d = v.get("deps"); d && d->is_obj()) { p.deps_present = d->boolean("present", false); p.deps_current = d->boolean("current", false); }
    if (const auto* s = v.get("simulator"); s && s->is_obj()) { p.sim_udid = s->str("udid"); p.sim_name = s->str("name"); p.sim_state = s->str("state"); }
    if (const auto* i = v.get("installed"); i && i->is_obj()) {
        p.installed_fingerprint = i->str("fingerprint");
        p.installed_udid = i->str("udid");
        p.installed_bundle = i->str("bundleId");
        p.installed_on_sim = i->boolean("onSimulator", false);
    }
    return p;
}

enum class InstallStep { Ready, Install, Build, Fail };
struct InstallPlan { InstallStep step = InstallStep::Fail; std::string why, artifact; bool warn = false; };
// after_build: this probe follows a build, so "build" again would loop.
inline InstallPlan plan_install(const Probe& p, bool force_build, bool after_build = false) {
    InstallPlan r;
    auto fail = [&](const std::string& why) { r.step = InstallStep::Fail; r.why = why; return r; };
    if (!p.ok) return fail(p.error.empty() ? "the Mac helper failed" : p.error);
    if (!p.exists) return fail("there is no project at " + p.dir + " in the Mac");
    if (!p.package_json) return fail(p.dir + " has no package.json");
    if (!p.profile_error.empty()) return fail(p.profile_error);
    if (p.sim_udid.empty()) return fail(p.sim_error.empty() ? "no iOS simulator" : p.sim_error);
    const bool on_sim = p.installed_on_sim && p.installed_udid == p.sim_udid;
    if (force_build && !after_build) { r.step = InstallStep::Build; r.why = "--build"; return r; }
    if (p.fingerprint.empty()) {
        // No @expo/fingerprint: wsm dev can't tell whether native code changed.
        if (on_sim) { r.step = InstallStep::Ready; r.warn = true; r.why = "can't compute the native fingerprint, so keeping the installed dev client (--build forces a new one)"; return r; }
        if (!p.artifact.empty()) { r.step = InstallStep::Install; r.artifact = p.artifact; return r; }
        if (after_build) return fail("the build finished but its output was not found");
        r.step = InstallStep::Build; r.why = "no dev client installed yet"; return r;
    }
    if (on_sim && p.installed_fingerprint == p.fingerprint) { r.step = InstallStep::Ready; r.why = "native code unchanged"; return r; }
    if (!p.artifact.empty()) {
        r.step = InstallStep::Install; r.artifact = p.artifact;
        r.why = on_sim ? "native code changed since the installed build; an earlier build matches" : "reusing a build with this native fingerprint";
        return r;
    }
    if (after_build) return fail("the build finished but macbuild recorded no build with fingerprint " + p.fingerprint.substr(0, 12));
    r.step = InstallStep::Build;
    r.why = on_sim ? "native code changed (fingerprint " + p.installed_fingerprint.substr(0, 7) + " -> " + p.fingerprint.substr(0, 7) + ")"
                   : "no build with this native fingerprint yet";
    return r;
}

// ---------------------------------------------------------------- where Metro runs

// Measured file-change-to-hot-update latency on this PC (`wsm dev bench`, runtime\config\dev-bench.json).
struct Bench {
    bool ok = false;
    double windows_ms = 0, mac_ms = 0;       // medians
    double windows_p90 = 0, mac_p90 = 0;
    int windows_n = 0, mac_n = 0;
    int64_t when_ms = 0;
    std::string project;
};
inline double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const double idx = p * static_cast<double>(v.size() - 1);
    const size_t lo = static_cast<size_t>(idx);
    const size_t hi = std::min(lo + 1, v.size() - 1);
    return v[lo] + (v[hi] - v[lo]) * (idx - static_cast<double>(lo));
}
inline double median(const std::vector<double>& v) { return percentile(v, 0.5); }
inline std::string fmt_ms(double ms) {
    char b[32];
    std::snprintf(b, sizeof b, ms < 10 ? "%.1f" : "%.0f", ms);
    return b;
}
inline std::string bench_json(const Bench& b) {
    return "{\"project\":" + mj::quote(b.project) + ",\"when_ms\":" + std::to_string(b.when_ms) +
           ",\"windows\":{\"median_ms\":" + fmt_ms(b.windows_ms) + ",\"p90_ms\":" + fmt_ms(b.windows_p90) + ",\"n\":" + std::to_string(b.windows_n) + "}" +
           ",\"mac\":{\"median_ms\":" + fmt_ms(b.mac_ms) + ",\"p90_ms\":" + fmt_ms(b.mac_p90) + ",\"n\":" + std::to_string(b.mac_n) + "}}";
}
inline Bench parse_bench(const std::string& json) {
    Bench b;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return b;
    const auto* w = v.get("windows");
    const auto* m = v.get("mac");
    if (!w || !m || !w->is_obj() || !m->is_obj()) return b;
    b.project = v.str("project");
    b.when_ms = static_cast<int64_t>(v.num("when_ms", 0));
    b.windows_ms = w->num("median_ms", 0); b.windows_p90 = w->num("p90_ms", 0); b.windows_n = static_cast<int>(w->num("n", 0));
    b.mac_ms = m->num("median_ms", 0); b.mac_p90 = m->num("p90_ms", 0); b.mac_n = static_cast<int>(m->num("n", 0));
    b.ok = b.windows_n >= 3 && b.mac_n >= 3 && b.windows_ms > 0 && b.mac_ms > 0;
    return b;
}

// Without a measurement on this PC: Windows. See docs/wsm-dev.md ("Where Metro runs") for the numbers behind it: no
// sync hop in the reload path, Metro's transform workers on the host's own cores, and the Mac's CPU and memory left
// to the simulator.
constexpr Metro kDefaultMetro = Metro::Windows;
// Within this margin the two are the same to a person, and the default wins.
inline bool clearly_faster(double a_ms, double b_ms) { return a_ms + std::max(15.0, 0.10 * b_ms) < b_ms; }

struct MetroInput {
    Metro requested = Metro::Auto;
    bool windows_src = false;     // a Windows folder with package.json
    bool windows_node = false;    // node.exe on PATH
    Bench bench;                  // ok=false: not measured
};
struct MetroChoice { Metro metro = Metro::Mac; std::string why; bool error = false; };
inline MetroChoice choose_metro(const MetroInput& in) {
    MetroChoice c;
    if (in.requested == Metro::Mac) { c.metro = Metro::Mac; c.why = "--metro mac"; return c; }
    if (in.requested == Metro::Windows) {
        c.metro = Metro::Windows; c.why = "--metro windows";
        if (!in.windows_src) { c.error = true; c.why = "--metro windows needs the project's Windows folder (run wsm dev in it, or --src)"; }
        else if (!in.windows_node) { c.error = true; c.why = "--metro windows needs Node.js on Windows (node.exe on PATH)"; }
        return c;
    }
    if (!in.windows_src) { c.metro = Metro::Mac; c.why = "the project is only in the Mac"; return c; }
    if (!in.windows_node) { c.metro = Metro::Mac; c.why = "Node.js isn't installed on Windows"; return c; }
    if (in.bench.ok) {
        const std::string nums = "windows " + fmt_ms(in.bench.windows_ms) + " ms, mac " + fmt_ms(in.bench.mac_ms) + " ms (wsm dev bench)";
        if (clearly_faster(in.bench.mac_ms, in.bench.windows_ms)) { c.metro = Metro::Mac; c.why = "faster here: " + nums; return c; }
        if (clearly_faster(in.bench.windows_ms, in.bench.mac_ms)) { c.metro = Metro::Windows; c.why = "faster here: " + nums; return c; }
        c.metro = kDefaultMetro; c.why = "about the same here (" + nums + "); the default"; return c;
    }
    c.metro = kDefaultMetro;
    c.why = "the default (wsm dev bench measures this PC)";
    return c;
}

// The URL the app in the simulator loads Metro from. QEMU's user-mode network gives the Mac 10.0.2.2 for this PC's
// loopback, so Metro on Windows needs no tunnel and listens on 127.0.0.1 only.
inline std::string metro_url(Metro m, int port) {
    return std::string(m == Metro::Windows ? "http://10.0.2.2:" : "http://localhost:") + std::to_string(port);
}
inline std::string metro_hostname(Metro m) { return m == Metro::Windows ? "10.0.2.2" : "localhost"; }

// Metro on Windows, run with node.exe directly (no .cmd shims, so no cmd.exe quoting). Empty: no CLI in node_modules.
// --localhost makes Expo listen on 127.0.0.1 only (no firewall prompt, nothing on the LAN); REACT_NATIVE_PACKAGER_HOSTNAME
// (set by the plumbing) puts 10.0.2.2 in the URLs it hands out and lets requests for that host in.
inline std::vector<std::string> windows_metro_args(bool expo_cli, bool rn_cli, int port) {
    if (expo_cli) return {"node_modules\\expo\\bin\\cli", "start", "--dev-client", "--localhost", "--port", std::to_string(port)};
    if (rn_cli) return {"node_modules\\react-native\\cli.js", "start", "--host", "127.0.0.1", "--port", std::to_string(port)};
    return {};
}

// The file `wsm dev bench` appends a comment to: --file, else the app entry from package.json "main" when it is a file of
// the project, else the usual entries. `exists` says whether a project-relative path is a file.
template <class Exists>
inline std::string pick_bench_file(const std::string& main_field, Exists exists) {
    std::vector<std::string> c;
    if (!main_field.empty() && main_field.rfind("node_modules", 0) != 0 && main_field.find("..") == std::string::npos && main_field.find('/') != 0) {
        std::string m = main_field;
        if (m.rfind("./", 0) == 0) m.erase(0, 2);
        c.push_back(m);
        for (const char* ext : {".js", ".jsx", ".ts", ".tsx"}) c.push_back(m + ext);
    }
    for (const char* f : {"App.tsx", "App.jsx", "App.js", "App.ts", "app/_layout.tsx", "app/_layout.jsx", "app/_layout.js", "src/app/_layout.tsx",
                          "src/App.tsx", "src/App.js", "app/index.tsx", "index.js", "index.ts"})
        c.push_back(f);
    for (const auto& f : c) if (safe_rel(f) && exists(f)) return f;
    return {};
}
inline std::string bench_marker(int run) { return "\n// wsm dev bench " + std::to_string(run) + "\n"; }

// ---------------------------------------------------------------- the loop: what to do next

// One look at everything (every 2 s). `needs_*` flags are what the loop is configured to use.
struct Health {
    bool daemon_up = true;
    bool mac_ready = true;              // /api/vm/status: ready and the guest helper connected
    std::string mac_state = "ready";
    bool session_alive = true;          // the ssh session to the Mac helper (sync + control)
    bool metro_alive = true;            // Metro's process (Windows) or its ssh session (Mac)
    bool metro_ready = false;           // Metro answered /status
    bool app_down = false;              // the Mac helper pushed "A stopped" for the app it last opened
    bool app_reopen_wait = false;       // ... and the reopen backoff isn't over (AppWatch)
    bool building = false;              // a rebuild is running
    bool native_dirty = false;          // native-sensitive files changed since the last fingerprint check
    bool metro_dirty = false;           // metro/babel config changed
    bool open_app = true;               // --no-open turns keeping the app open off
    bool disconnected = false;          // the Mac was gone (or the session dropped) since the last reconnect
};
enum class Action { None, WaitWsm, WaitMac, Reconnect, RestartSession, RestartMetro, CheckNative, OpenApp };
inline const char* action_name(Action a) {
    switch (a) {
        case Action::None: return "none";
        case Action::WaitWsm: return "wait-wsm";
        case Action::WaitMac: return "wait-mac";
        case Action::Reconnect: return "reconnect";
        case Action::RestartSession: return "restart-session";
        case Action::RestartMetro: return "restart-metro";
        case Action::CheckNative: return "check-native";
        case Action::OpenApp: return "open-app";
    }
    return "?";
}
// The most urgent thing; the plumbing does it, looks again, and so on. A Mac that rests or shuts down is waited for, not
// woken: the person (or Windows' sleep) did that. When it is back, everything that died is restarted and the app reopened.
inline Action next_action(const Health& h) {
    if (!h.daemon_up) return Action::WaitWsm;
    if (!h.mac_ready) return Action::WaitMac;
    if (h.disconnected) return Action::Reconnect;
    if (!h.session_alive) return Action::RestartSession;
    if (!h.metro_alive || h.metro_dirty) return Action::RestartMetro;
    if (h.native_dirty && !h.building) return Action::CheckNative;
    // The app ended (a crash, or the person closed it): open it again once Metro can serve it.
    if (h.open_app && h.metro_ready && !h.building && h.app_down && !h.app_reopen_wait) return Action::OpenApp;
    return Action::None;
}

// Restarts back off: 1, 2, 4, ... 30 s, so a Metro that dies at once doesn't spin.
inline int64_t backoff_ms(int attempt) {
    if (attempt <= 0) return 0;
    int64_t ms = 1000;
    for (int i = 1; i < attempt && ms < 30000; ++i) ms *= 2;
    return std::min<int64_t>(ms, 30000);
}

// The app in the simulator, from the Mac helper's pushed lines: after each open it waits on the app's process and
// says "A running <pid>", then "A stopped" when it ends. Nothing asks; the loop only hears.
struct AppEvent { bool ok = false, running = false; int64_t pid = 0; };
inline AppEvent parse_app(const std::string& text) {
    AppEvent e;
    if (text == "stopped") { e.ok = true; return e; }
    if (text.rfind("running ", 0) == 0) {
        const std::string n = text.substr(8);
        if (!n.empty() && n.size() < 12 && n.find_first_not_of("0123456789") == std::string::npos) { e.ok = true; e.running = true; e.pid = std::stoll(n); }
    }
    return e;
}
// An app that ran this long and then ended is reopened at once; one that keeps ending sooner (crashing at start) is
// reopened with the backoff, so a crash loop doesn't spin.
constexpr int64_t kAppStableMs = 30000;
struct AppWatch {
    bool known = false, running = false;
    int64_t pid = 0, since_ms = 0;
    int reopens = 0;
    int64_t reopen_at = 0;
    void on(const AppEvent& e, int64_t now) {
        if (!e.ok) return;
        if (e.running) { running = true; pid = e.pid; since_ms = now; }
        else {
            if (running && now - since_ms >= kAppStableMs) reopens = 0;
            running = false; pid = 0;
        }
        known = true;
    }
    bool down() const { return known && !running; }
    bool waiting(int64_t now) const { return now < reopen_at; }
    // We open it (start, reload, reconnect): what the helper says next is about this open.
    void opened() { known = false; }
    void reopening(int64_t now) { reopen_at = now + backoff_ms(++reopens); known = false; }
};

// What happens when native code changed (the fingerprint differs from the installed dev client's).
enum class NativeStep { Nothing, Rebuild, WarnOnly };
inline NativeStep on_fingerprint(const std::string& installed, const std::string& now, bool rebuild_allowed) {
    if (now.empty() || now == installed) return NativeStep::Nothing;
    return rebuild_allowed ? NativeStep::Rebuild : NativeStep::WarnOnly;
}

// ---------------------------------------------------------------- the status line

struct StatusView {
    std::string project;
    Metro metro = Metro::Windows;
    int port = 8081;
    std::string metro_state;        // starting | ready | restarting | down
    std::string app_state;          // running | opening | not running | (empty: unknown)
    std::string sim_name;
    std::string mac_state;          // ready | resting | ...
    std::string native;             // "a1b2c3d" | "checking" | "rebuilding 3 min" | "changed (--no-rebuild)"
    int64_t synced_files = 0;
    double last_sync_ms = -1;       // the last change's Windows -> Mac copy time
    int64_t reloads = 0;            // hot updates seen (Metro's "bundled" lines)
};
inline std::string status_line(const StatusView& s, size_t width = 0) {
    std::string o = s.project + "  metro " + std::string(s.metro == Metro::Windows ? "windows" : "mac") + ":" + std::to_string(s.port) + " " + s.metro_state;
    o += "  app " + (s.app_state.empty() ? std::string("?") : s.app_state);
    if (!s.sim_name.empty()) o += " (" + s.sim_name + ")";
    if (s.mac_state != "ready") o += "  mac " + s.mac_state;
    if (!s.native.empty()) o += "  native " + s.native;
    if (s.synced_files > 0) o += "  synced " + std::to_string(s.synced_files) + (s.last_sync_ms >= 0 ? " (" + fmt_ms(s.last_sync_ms) + " ms)" : "");
    if (width > 4 && o.size() > width - 1) o = o.substr(0, width - 4) + "...";
    return o;
}

// ---------------------------------------------------------------- talking to the Mac helper

// The helper is part of the guest payload (docs/guest-bundle.md): `~/bin/wsmg dev ARGS`, which finds Node 22+ itself.
// Without wsmg the command exits 199, as every wsmg-first host command does (wsm/guest_tool.hpp).
constexpr int kHelperVersion = 2;   // VERSION in wsm-dev.mjs this wsm.exe speaks
inline std::string helper_command(const std::vector<std::string>& args) {
    return "[ -x \"$HOME/bin/wsmg\" ] || exit " + std::to_string(guesttool::kNoWsmg) + "; exec \"$HOME/bin/wsmg\" dev " + macshell::join_args(args);
}
// `wsmg dev version`, once per session start: is the Mac's payload new enough, and does it have Node?
struct HelperCheck { bool ok = false; std::string why; };
inline HelperCheck check_helper(int exit_code, const std::string& out, const std::string& err) {
    HelperCheck h;
    std::string e = err;
    while (!e.empty() && (e.back() == '\n' || e.back() == '\r' || e.back() == ' ')) e.pop_back();
    if (const size_t nl = e.find_last_of('\n'); nl != std::string::npos) e = e.substr(nl + 1);   // the last line says why
    if (e.rfind("wsmg: ", 0) == 0) e = e.substr(6);
    const std::string update = "WSM updates them about 30 s after the Mac connects; Manager > General > WSM tools in macOS shows it and has Update";
    if (exit_code == guesttool::kNoWsmg) { h.why = "WSM's tools aren't installed in the Mac yet (no ~/bin/wsmg). " + update; return h; }
    if (exit_code == 2 && err.find("unknown command: dev") != std::string::npos) {
        h.why = "WSM's tools in the Mac are older than this wsm.exe (no `wsmg dev`). " + update;
        return h;
    }
    if (exit_code == 3 || exit_code == 4) { h.why = e.empty() ? "wsm dev needs Node.js 22 or newer in the Mac" : e; return h; }
    if (exit_code == 127) { h.why = "WSM's tools in the Mac are incomplete (" + (e.empty() ? std::string("exit 127") : e) + "): Manager > General > WSM tools in macOS > Reinstall, or `wsmg doctor` in the Mac"; return h; }
    if (exit_code == macshell::kNoMac) { h.why = "can't reach the Mac over ssh" + (e.empty() ? std::string() : ": " + e); return h; }
    if (exit_code != 0) { h.why = "the Mac helper failed (exit " + std::to_string(exit_code) + (e.empty() ? std::string(")") : "): " + e); return h; }
    std::string v = out;
    while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
    if (v.empty() || v.size() > 6 || v.find_first_not_of("0123456789") != std::string::npos) { h.why = "the Mac helper gave no version (" + v.substr(0, 60) + ")"; return h; }
    if (std::stoi(v) < kHelperVersion) { h.why = "WSM's tools in the Mac are older than this wsm.exe (wsm dev helper " + v + ", needs " + std::to_string(kHelperVersion) + "). " + update; return h; }
    h.ok = true;
    return h;
}
inline std::vector<std::string> session_args(const std::string& project, const std::string& mac_dir) {
    std::vector<std::string> a = {"session", "--name", project};
    if (!mac_dir.empty()) { a.push_back("--dir"); a.push_back(mac_dir); }
    return a;
}

// Request headers (the helper's protocol, see wsm-dev.mjs).
inline std::string rule_line(const Rule& r) { return "I " + r.kind + " " + r.value + "\n"; }
inline std::string write_header(size_t len, int64_t mtime_ms, const std::string& rel) {
    return "W " + std::to_string(len) + " " + std::to_string(mtime_ms) + " " + rel + "\n";
}
inline std::string delete_line(const std::string& rel) { return "D " + rel + "\n"; }
inline std::string sync_line(int64_t seq) { return "S " + std::to_string(seq) + "\n"; }
inline std::string control_line(int64_t id, const std::string& verb, const std::string& json_args) {
    return "C " + std::to_string(id) + " " + verb + " " + (json_args.empty() ? std::string("{}") : json_args) + "\n";
}
struct Entry { std::string rel; uint64_t size = 0; int64_t mtime_ms = 0; };
inline std::string listing(const std::vector<Entry>& files) {
    std::string o = "L " + std::to_string(files.size()) + "\n";
    for (const auto& f : files) o += std::to_string(f.size) + " " + std::to_string(f.mtime_ms) + " " + f.rel + "\n";
    return o;
}

// One line from the helper.
struct Reply {
    char kind = '?';         // N X (list headers), S (sync point), R (control answer), O (control output), E (error),
                             // A (the app's state, pushed), P (a path in a list)
    int64_t id = 0;          // R/O: the request id; S: the sequence; N/X: the count
    std::string text;        // R: the JSON; O/E/A: the text; P: the path
    int64_t files = 0, bytes = 0, ms = 0;   // S
};
// `in_list`: the reader is inside an N or X list, so a line is a path.
inline Reply parse_reply(const std::string& line_in, bool in_list) {
    std::string line = line_in;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    Reply r;
    if (in_list) { r.kind = 'P'; r.text = line; return r; }
    if (line.size() < 2 || line[1] != ' ') { r.text = line; return r; }
    const char k = line[0];
    const std::string rest = line.substr(2);
    auto num = [](const std::string& s, size_t& pos) -> int64_t {
        while (pos < s.size() && s[pos] == ' ') ++pos;
        size_t e = pos;
        while (e < s.size() && (std::isdigit(static_cast<unsigned char>(s[e])) || (e == pos && s[e] == '-'))) ++e;
        const int64_t v = e > pos ? std::strtoll(s.substr(pos, e - pos).c_str(), nullptr, 10) : -1;
        pos = e;
        return v;
    };
    size_t pos = 0;
    if (k == 'N' || k == 'X') { r.kind = k; r.id = num(rest, pos); return r; }
    if (k == 'S') {
        r.kind = 'S'; r.id = num(rest, pos); r.files = num(rest, pos); r.bytes = num(rest, pos); r.ms = num(rest, pos);
        return r;
    }
    if (k == 'R' || k == 'O') {
        r.kind = k; r.id = num(rest, pos);
        r.text = pos < rest.size() ? rest.substr(pos + 1) : std::string();
        return r;
    }
    if (k == 'E' || k == 'A') { r.kind = k; r.text = rest; return r; }
    r.text = line;
    return r;
}

// "U <epoch ms> <modules>" from the bench probe -> the epoch ms, or -1.
inline int64_t parse_update(const std::string& line) {
    if (line.rfind("U ", 0) != 0) return -1;
    size_t e = 2;
    while (e < line.size() && std::isdigit(static_cast<unsigned char>(line[e]))) ++e;
    return e > 2 ? std::strtoll(line.substr(2, e - 2).c_str(), nullptr, 10) : -1;
}

// The Metro output lines worth counting: one per bundle or hot update Expo prints.
inline bool metro_bundled_line(const std::string& l) {
    return l.find("Bundled ") != std::string::npos || l.find("bundled ") != std::string::npos;
}

// ---------------------------------------------------------------- wsmd's event stream

// GET /api/events (wsm/api_events.hpp): wsmd pushes its state when it changes and a ping every 2 s, so `wsm dev` hears
// the Mac rest, sleep, wake and come back instead of asking. Feed it the bytes as they arrive (HTTP head included).
struct SseEvent { std::string event, data; };
class SseReader {
public:
    std::vector<SseEvent> push(const std::string& chunk) {
        std::vector<SseEvent> out;
        buf_ += chunk;
        if (!head_done_) {
            const size_t end = buf_.find("\r\n\r\n");
            if (end == std::string::npos) { if (buf_.size() > 16384) { status_ = -1; buf_.clear(); } return out; }
            status_ = buf_.rfind("HTTP/1.", 0) == 0 && buf_.size() > 12 ? std::atoi(buf_.c_str() + 9) : -1;
            buf_.erase(0, end + 4);
            head_done_ = true;
        }
        size_t nl;
        while ((nl = buf_.find('\n')) != std::string::npos) {
            std::string line = buf_.substr(0, nl);
            buf_.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) {
                if (has_data_ || !event_.empty()) out.push_back({event_.empty() ? std::string("message") : event_, data_});
                event_.clear(); data_.clear(); has_data_ = false;
                continue;
            }
            if (line[0] == ':') continue;
            const size_t colon = line.find(':');
            const std::string field = line.substr(0, colon);
            std::string value = colon == std::string::npos ? std::string() : line.substr(colon + 1);
            if (!value.empty() && value[0] == ' ') value.erase(0, 1);
            if (field == "event") event_ = value;
            else if (field == "data") { if (has_data_) data_ += "\n"; data_ += value; has_data_ = true; }
        }
        if (buf_.size() > (1u << 22)) buf_.clear();   // a line that never ends: drop it
        return out;
    }
    int status() const { return status_; }   // 0 until the head arrived; -1 for a head that isn't HTTP
private:
    bool head_done_ = false, has_data_ = false;
    int status_ = 0;
    std::string buf_, event_, data_;
};
// The VM part of a "state" event, as GET /api/vm/status gives it (ok=false: no VM document in it).
inline macshell::VmStatus vm_of_state(const std::string& data) {
    macshell::VmStatus st;
    mj::Value v;
    if (!mj::parse(data, v) || !v.is_obj()) return st;
    const mj::Value* vm = v.get("vm");
    if (!vm || !vm->is_obj()) return st;
    st.state = vm->str("state");
    st.ok = !st.state.empty();
    st.guest_connected = vm->boolean("guest_connected", false);
    return st;
}
// How the status line names the Mac's state.
inline std::string mac_state_name(bool known, const macshell::VmStatus& st) {
    if (!known) return "unknown";
    if (macshell::ready(st)) return "ready";
    if (st.state == "paused") return "resting";
    if (st.state == "stopped") return "shut down";
    if (st.state == "ready") return "connecting";   // macOS is up, WSM's helper in it not yet
    return st.state.empty() ? "unknown" : st.state;
}

}  // namespace wsm::runtime::devloop
