#pragma once
// `wsm build`: the pure half (docs/wsm-build.md). MacBuild (~/.macbuild in macOS) runs `eas build --local`; its log
// has EAS's [PHASE] markers, and its eas_pty.py adds "[PHASE] <ISO time>" the first time it sees each phase. This header
// turns those logs, MacBuild's meta.json and the driver's probes into stage timings, deltas against the previous build,
// diagnostics, a table and a JSON report. No OS calls: tests/wsm_mac_build_tests.cpp runs it on fixture logs.
#include "wsm/mini_json.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wsm::runtime::macbuild {

// ---------------------------------------------------------------- time

inline int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {   // H. Hinnant's algorithm
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// "2026-11-08T04:47:27-08:00" (also Z, -0800, fractions of a second) to Unix ms; -1 when it isn't one, or has no zone
// (a local time without its offset can't be compared with the Mac's clock).
inline int64_t iso8601_ms(std::string_view s) {
    auto num = [&](size_t at, size_t n, int& out) {
        if (at + n > s.size()) return false;
        out = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            out = out * 10 + (s[i] - '0');
        }
        return true;
    };
    int y, mo, d, h, mi, se;
    if (!num(0, 4, y) || s.size() < 19 || s[4] != '-' || !num(5, 2, mo) || s[7] != '-' || !num(8, 2, d) ||
        (s[10] != 'T' && s[10] != ' ') || !num(11, 2, h) || s[13] != ':' || !num(14, 2, mi) || s[16] != ':' || !num(17, 2, se))
        return -1;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return -1;
    size_t i = 19;
    int frac_ms = 0;
    if (i < s.size() && s[i] == '.') {
        ++i;
        int digits = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            if (digits < 3) frac_ms = frac_ms * 10 + (s[i] - '0');
            ++digits;
            ++i;
        }
        if (digits == 0) return -1;
        for (int k = digits; k < 3; ++k) frac_ms *= 10;
    }
    if (i >= s.size()) return -1;
    int offset_min = 0;
    if (s[i] == 'Z') {
        ++i;
    } else if (s[i] == '+' || s[i] == '-') {
        const int sign = s[i] == '-' ? -1 : 1;
        int oh, om;
        if (!num(i + 1, 2, oh)) return -1;
        size_t j = i + 3;
        if (j < s.size() && s[j] == ':') ++j;
        if (!num(j, 2, om)) return -1;
        offset_min = sign * (oh * 60 + om);
        i = j + 2;
    } else {
        return -1;
    }
    if (i != s.size()) return -1;
    const int64_t days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
    return ((days * 86400 + h * 3600 + mi * 60 + se) - offset_min * 60LL) * 1000 + frac_ms;
}

// 45s, 1m 17s, 24m 03s, 1h 02m. Negative or unknown: "-".
inline std::string fmt_duration(int64_t ms) {
    if (ms < 0) return "-";
    const int64_t s = (ms + 500) / 1000;
    char b[32];
    if (s >= 3600) std::snprintf(b, sizeof b, "%lldh %02lldm", static_cast<long long>(s / 3600), static_cast<long long>((s % 3600 + 30) / 60));
    else if (s >= 60) std::snprintf(b, sizeof b, "%lldm %02llds", static_cast<long long>(s / 60), static_cast<long long>(s % 60));
    else std::snprintf(b, sizeof b, "%llds", static_cast<long long>(s));
    return b;
}
// +3s, -1m 05s, ±0s
inline std::string fmt_delta(int64_t ms) {
    const int64_t r = ms >= 0 ? (ms + 500) / 1000 : -((-ms + 500) / 1000);
    if (r == 0) return "\xC2\xB1" "0s";
    return (r > 0 ? "+" : "-") + fmt_duration((r > 0 ? r : -r) * 1000);
}
// 1:17, 24:03, 1:02:09 (the elapsed column of the live lines)
inline std::string fmt_clock(int64_t ms) {
    if (ms < 0) ms = 0;
    const int64_t s = ms / 1000;
    char b[32];
    if (s >= 3600) std::snprintf(b, sizeof b, "%lld:%02lld:%02lld", static_cast<long long>(s / 3600), static_cast<long long>(s % 3600 / 60), static_cast<long long>(s % 60));
    else std::snprintf(b, sizeof b, "%lld:%02lld", static_cast<long long>(s / 60), static_cast<long long>(s % 60));
    return b;
}
// 812 MB, 2.1 GB (from KiB)
inline std::string fmt_kb(int64_t kb) {
    if (kb < 0) return "-";
    char b[32];
    if (kb >= 1024LL * 1024) std::snprintf(b, sizeof b, "%.1f GB", static_cast<double>(kb) / (1024.0 * 1024.0));
    else std::snprintf(b, sizeof b, "%lld MB", static_cast<long long>((kb + 512) / 1024));
    return b;
}
// The reverse of MacBuild's formatDuration ("2m 03s", "45s", "1h 2m"); -1 when it isn't one.
inline int64_t parse_duration(std::string_view s) {
    int64_t total = 0;
    bool any = false;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        if (i >= s.size()) break;
        int64_t n = 0;
        size_t d = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') { n = n * 10 + (s[i] - '0'); ++i; ++d; }
        if (d == 0 || i >= s.size()) return -1;
        const char u = s[i++];
        if (u == 'h') total += n * 3600;
        else if (u == 'm') total += n * 60;
        else if (u == 's') total += n;
        else return -1;
        any = true;
    }
    return any ? total * 1000 : -1;
}

// ---------------------------------------------------------------- log lines

// Without terminal escapes (CSI and OSC sequences) and carriage returns: the log is a pty's output.
inline std::string strip_ansi(std::string_view in) {
    std::string o;
    o.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        const char c = in[i];
        if (c == '\x1b' && i + 1 < in.size()) {
            if (in[i + 1] == '[') {
                i += 2;
                while (i < in.size() && !(in[i] >= 0x40 && in[i] <= 0x7e)) ++i;
                continue;
            }
            if (in[i + 1] == ']') {
                i += 2;
                while (i < in.size() && in[i] != '\x07' && !(in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '\\')) ++i;
                if (i < in.size() && in[i] == '\x1b') ++i;
                continue;
            }
            ++i;
            continue;
        }
        if (c == '\r') continue;
        o.push_back(c);
    }
    return o;
}

inline bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }
inline std::string lower(std::string_view s) {
    std::string o(s);
    for (auto& c : o) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return o;
}
inline std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r')) --b;
    return std::string(s.substr(a, b - a));
}

// EAS's build phases without an underscore; any other [NAME] needs one, so a tool's "[WARN]" or "[INFO]" is not a phase.
inline bool is_known_single_word_phase(std::string_view n) {
    static const char* const k[] = {"PREBUILD", "QUEUE", "UNKNOWN"};
    for (const char* x : k) if (n == x) return true;
    return false;
}

// The first "[NAME]" in a line, NAME as MacBuild reads it ([A-Z][A-Z_]{3,}) and phase-like (see above).
inline bool phase_token(std::string_view line, std::string& name) {
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] != '[') continue;
        size_t j = i + 1;
        if (j >= line.size() || line[j] < 'A' || line[j] > 'Z') continue;
        while (j < line.size() && ((line[j] >= 'A' && line[j] <= 'Z') || line[j] == '_')) ++j;
        if (j >= line.size() || line[j] != ']' || j - i - 1 < 4) continue;
        const std::string_view n = line.substr(i + 1, j - i - 1);
        if (n.find('_') == std::string_view::npos && !is_known_single_word_phase(n)) continue;
        name.assign(n);
        return true;
    }
    return false;
}

// eas_pty.py's stamp line: exactly "[NAME] <ISO time>".
inline bool phase_stamp(std::string_view line, std::string& name, int64_t& ms) {
    const std::string t = trim(line);
    if (t.size() < 4 || t[0] != '[') return false;
    const size_t close = t.find(']');
    if (close == std::string::npos || close + 2 > t.size() || t[close + 1] != ' ') return false;
    std::string n;
    if (!phase_token(std::string_view(t).substr(0, close + 1), n) || n.size() != close - 1) return false;
    const int64_t v = iso8601_ms(std::string_view(t).substr(close + 2));
    if (v < 0) return false;
    name = n;
    ms = v;
    return true;
}

// The coarse stage a phase belongs to: what the live lines and the summary group by.
inline std::string group_of(std::string_view phase) {
    if (phase == "INSTALL_PODS") return "pods";
    if (phase == "EAGER_BUNDLE") return "bundle";
    if (phase == "RUN_FASTLANE") return "xcode";
    if (phase == "RUN_GRADLEW") return "gradle";
    return "eas-other";
}
inline const std::vector<std::string>& group_order() {
    static const std::vector<std::string> g = {"pre-eas", "pods", "bundle", "xcode", "gradle", "eas-other", "after-eas"};
    return g;
}

// ---------------------------------------------------------------- one log, as it is read

struct Phase {
    std::string name;
    int64_t seen_ms = -1;    // when the driver read its first line (this run only)
    int64_t stamp_ms = -1;   // eas_pty's stamp (whole seconds)
    int64_t at() const { return seen_ms >= 0 ? seen_ms : stamp_ms; }
};

struct LogStats {
    std::vector<Phase> phases;
    int64_t eas_end_ms = -1;      // "macbuild: phase times": eas has exited (this run only)
    int64_t last_phase_ms = -1;   // MacBuild's own figure for the last phase, from that summary
    int64_t built_ms = -1;        // MacBuild's "built: <path>" (stdout)
    std::string built, failure;   // the artifact line; the first error line
    bool sim_destination = false, device_destination = false;   // xcodebuild -destination generic/platform=iOS[ Simulator]
    bool arch_override = false;   // ARCHS=, ONLY_ACTIVE_ARCH=YES or EXCLUDED_ARCHS on that command line
    bool arm64_sim_text = false;  // an arm64 simulator triple anywhere in the Xcode output
    bool caching_off_cmd = false; // COMPILATION_CACHE_ENABLE_CACHING=NO on the command line
    int cache_hits = 0, cache_misses = 0;   // compile-job cache remarks, when Xcode prints them
    size_t lines = 0;
};

class LogScanner {
public:
    // One build.log line, read at ms (-1: unknown, a past build). Returns the index of the phase this line starts.
    std::optional<size_t> feed(std::string_view raw, int64_t ms) {
        const std::string line = strip_ansi(raw);
        ++s_.lines;
        std::string name;
        int64_t stamp = -1;
        std::optional<size_t> started;
        if (phase_stamp(line, name, stamp)) {
            const size_t k = find_or_add(name, ms, started);
            if (s_.phases[k].stamp_ms < 0) s_.phases[k].stamp_ms = stamp;
            return started;
        }
        if (phase_token(line, name)) find_or_add(name, ms, started);
        if (line.rfind("macbuild: phase times", 0) == 0) { in_summary_ = true; if (ms >= 0 && s_.eas_end_ms < 0) s_.eas_end_ms = ms; return started; }
        if (in_summary_) { summary_line(line); return started; }
        const std::string cur = s_.phases.empty() ? std::string() : s_.phases.back().name;
        if (cur == "RUN_FASTLANE" || cur.empty()) xcode_line(line);
        if (s_.failure.empty() && is_failure(line)) s_.failure = trim(line).substr(0, 300);
        return started;
    }
    // One line of MacBuild's own output (stdout: "building ...", "built: ...", "build failed ...").
    void feed_out(std::string_view raw, int64_t ms) {
        const std::string line = trim(strip_ansi(raw));
        if (line.rfind("built: ", 0) == 0) { s_.built = line.substr(7); if (s_.built_ms < 0) s_.built_ms = ms; }
        else if (line.rfind("build failed", 0) == 0 && s_.failure.empty()) s_.failure = line.substr(0, 300);
    }
    const LogStats& stats() const { return s_; }

private:
    size_t find_or_add(const std::string& name, int64_t ms, std::optional<size_t>& started) {
        for (size_t k = 0; k < s_.phases.size(); ++k) if (s_.phases[k].name == name) return k;   // first sight only
        s_.phases.push_back(Phase{name, ms, -1});
        started = s_.phases.size() - 1;
        return s_.phases.size() - 1;
    }
    void summary_line(const std::string& line) {   // "  RUN_FASTLANE  13m 20s"
        const std::string t = trim(line);
        const size_t sp = t.find(' ');
        if (sp == std::string::npos || s_.phases.empty()) { in_summary_ = false; return; }   // not "NAME  <time>": the summary is over
        const std::string name = t.substr(0, sp);
        const int64_t d = parse_duration(trim(std::string_view(t).substr(sp)));
        if (name == "total" || d < 0) { in_summary_ = false; return; }
        if (name == s_.phases.back().name) s_.last_phase_ms = d;
    }
    void xcode_line(const std::string& line) {
        if (contains(line, "xcodebuild") && contains(line, "-destination")) {
            if (contains(line, "platform=iOS Simulator")) s_.sim_destination = true;
            else if (contains(line, "platform=iOS")) s_.device_destination = true;
            if (contains(line, "ARCHS=") || contains(line, "ONLY_ACTIVE_ARCH=YES") || contains(line, "EXCLUDED_ARCHS")) s_.arch_override = true;
            if (contains(line, "COMPILATION_CACHE_ENABLE_CACHING=NO")) s_.caching_off_cmd = true;
        }
        if (contains(line, "arm64-apple-ios") && contains(line, "-simulator")) s_.arm64_sim_text = true;
        const std::string l = lower(line);
        if (contains(l, "cache hit")) ++s_.cache_hits;
        else if (contains(l, "cache miss")) ++s_.cache_misses;
    }
    static bool is_failure(const std::string& line) {
        return contains(line, "\xE2\x9D\x8C") || contains(line, "** BUILD FAILED **") || contains(line, "** ARCHIVE FAILED **") ||
               contains(line, " error: ") || line.rfind("error: ", 0) == 0 || contains(line, "Build failed");
    }
    LogStats s_;
    bool in_summary_ = false;
};

// ---------------------------------------------------------------- a build's timings

struct Row {
    std::string name, group;
    int64_t ms = -1;   // -1: unknown
};

struct Record {
    std::string id, project, profile, platform, status, source;   // source: "wsm" (this tool's report) or "macbuild"
    int64_t started_ms = -1, finished_ms = -1;
    std::vector<Row> rows;
    std::string artifact, failure;
    int64_t total_ms() const { return started_ms >= 0 && finished_ms >= started_ms ? finished_ms - started_ms : -1; }
    int64_t row_ms(const std::string& name) const {
        for (auto& r : rows) if (r.name == name) return r.ms;
        return -1;
    }
    int64_t group_ms(const std::string& g) const {
        int64_t t = 0;
        bool any = false;
        for (auto& r : rows) if (r.group == g && r.ms >= 0) { t += r.ms; any = true; }
        return any ? t : -1;
    }
};

// Rows from a start, the phases, eas's end and the build's end: "pre-EAS", one per phase, "after EAS".
// eas_end < 0: the last phase runs to the end (unless last_phase_ms, MacBuild's figure for it, is known).
inline std::vector<Row> rows_from(int64_t start, const std::vector<Phase>& phases, int64_t eas_end, int64_t end, int64_t last_phase_ms = -1) {
    std::vector<Row> rows;
    if (!phases.empty()) {
        const int64_t first = phases.front().at();
        rows.push_back(Row{"pre-EAS", "pre-eas", start >= 0 && first >= start ? first - start : -1});
    }
    if (eas_end < 0 && last_phase_ms >= 0 && !phases.empty() && phases.back().at() >= 0) eas_end = phases.back().at() + last_phase_ms;
    for (size_t i = 0; i < phases.size(); ++i) {
        const int64_t a = phases[i].at();
        const int64_t b = i + 1 < phases.size() ? phases[i + 1].at() : (eas_end >= 0 ? eas_end : end);
        rows.push_back(Row{phases[i].name, group_of(phases[i].name), a >= 0 && b >= a ? b - a : -1});
    }
    if (!phases.empty() && eas_end >= 0 && end >= eas_end) rows.push_back(Row{"after EAS", "after-eas", end - eas_end});
    return rows;
}

inline std::string status_word(const std::string& s) { return s.empty() ? "unknown" : s; }

// A MacBuild build folder: meta.json plus the phase lines of its build.log (stamps and the "phase times" summary; the
// whole log works too). meta.phases (written by MacBuild's dashboard) fill in phases the log has no stamp for.
inline bool record_from_macbuild(const std::string& meta_json, const std::vector<std::string>& log_lines, Record& r) {
    mj::Value m;
    if (!mj::parse(meta_json, m) || !m.is_obj()) return false;
    r = Record{};
    r.source = "macbuild";
    r.id = m.str("id");
    r.project = m.str("project");
    r.profile = m.str("profile");
    r.platform = m.str("platform");
    r.status = m.str("status");
    r.started_ms = static_cast<int64_t>(m.num("startedAt", m.num("createdAt", -1)));
    r.finished_ms = static_cast<int64_t>(m.num("finishedAt", -1));
    r.failure = m.str("reason");
    if (r.id.empty()) return false;
    LogScanner sc;
    for (auto& l : log_lines) sc.feed(l, -1);
    std::vector<Phase> phases = sc.stats().phases;
    if (const mj::Value* mp = m.get("phases"); mp && mp->is_arr()) {
        for (auto& p : mp->a) {
            const std::string n = p.str("name");
            const int64_t at = static_cast<int64_t>(p.num("at", -1));
            auto it = std::find_if(phases.begin(), phases.end(), [&](const Phase& x) { return x.name == n; });
            if (it == phases.end()) phases.push_back(Phase{n, -1, at});
            else if (it->at() < 0) it->stamp_ms = at;
        }
        std::stable_sort(phases.begin(), phases.end(), [](const Phase& a, const Phase& b) { return a.at() < b.at(); });
    }
    r.failure = r.failure.empty() ? sc.stats().failure : r.failure;
    r.rows = rows_from(r.started_ms, phases, -1, r.finished_ms, sc.stats().last_phase_ms);
    return true;
}

// The newest finished, successful build of this project and profile before `before_ms`, other than exclude_id.
inline const Record* previous_of(const std::vector<Record>& all, const std::string& project, const std::string& profile,
                                 const std::string& exclude_id, int64_t before_ms) {
    const Record* best = nullptr;
    for (auto& r : all) {
        if (r.id == exclude_id || r.project != project || (!profile.empty() && r.profile != profile)) continue;
        if (r.status != "success" || r.started_ms < 0 || (before_ms >= 0 && r.started_ms >= before_ms)) continue;
        if (!best || r.started_ms > best->started_ms) best = &r;
    }
    return best;
}

// Records from both places, one per id: this tool's reports win over MacBuild's folder for the same build.
inline std::vector<Record> merge_records(std::vector<Record> wsm, const std::vector<Record>& mac) {
    for (auto& m : mac) {
        if (std::none_of(wsm.begin(), wsm.end(), [&](const Record& w) { return w.id == m.id; })) wsm.push_back(m);
    }
    std::sort(wsm.begin(), wsm.end(), [](const Record& a, const Record& b) { return a.started_ms > b.started_ms; });
    return wsm;
}

// ---------------------------------------------------------------- what macOS looked like (the driver's probe)

struct Memory {
    bool present = false, enabled = false, active = false;
    int64_t used_mib = -1, allowance_mib = -1, total_mib = -1, shrinks = -1, grows = -1;
    int pressure = -1;
};
inline Memory parse_memory(const mj::Value* v) {
    Memory m;
    if (!v || !v->is_obj()) return m;
    m.present = true;
    m.enabled = v->boolean("enabled", false);
    m.active = v->boolean("active", false);
    m.used_mib = static_cast<int64_t>(v->num("used_mib", -1));
    m.allowance_mib = static_cast<int64_t>(v->num("allowance_mib", -1));
    m.total_mib = static_cast<int64_t>(v->num("total_mib", -1));
    m.shrinks = static_cast<int64_t>(v->num("shrinks", -1));
    m.grows = static_cast<int64_t>(v->num("grows", -1));
    m.pressure = static_cast<int>(v->num("pressure", -1));
    return m;
}

struct Probe {
    bool ok = false;
    int64_t now_ms = -1, boot_s = -1;
    std::string arch, cpu;
    int arm64_capable = -1, ncpu = 0;
    double load1 = -1, load5 = -1, load15 = -1;
    std::vector<std::pair<std::string, int64_t>> panics;   // file name, mtime (s)
    Memory memory;
    std::string cas_path, xc_path, xc_caching;   // xc_caching: COMPILATION_CACHE_ENABLE_CACHING in fast.xcconfig
    int64_t cas_kb = -1;
    std::string plugin_path, plugin_source, plugin_version;   // EAS_LOCAL_BUILD_PLUGIN_PATH, where it was set, its version
    std::string eas_path, eas_version, eas_plugin_version;    // eas-cli, and the plugin version it asks for
    std::string macbuild_path;
    bool macbuild = false;
};

inline Probe parse_probe(const std::string& json) {
    Probe p;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj()) return p;
    p.ok = true;
    p.now_ms = static_cast<int64_t>(v.num("now_ms", -1));
    p.boot_s = static_cast<int64_t>(v.num("boot_s", -1));
    p.arch = v.str("arch");
    p.cpu = v.str("cpu");
    p.arm64_capable = static_cast<int>(v.num("arm64_capable", -1));
    p.ncpu = static_cast<int>(v.num("ncpu", 0));
    if (auto* l = v.get("load"); l && l->is_arr() && l->a.size() == 3) { p.load1 = l->a[0].n; p.load5 = l->a[1].n; p.load15 = l->a[2].n; }
    if (auto* pa = v.get("panics"); pa && pa->is_arr())
        for (auto& e : pa->a) if (e.is_arr() && e.a.size() == 2) p.panics.emplace_back(e.a[0].s, static_cast<int64_t>(e.a[1].n));
    p.memory = parse_memory(v.get("memory"));
    if (auto* c = v.get("cas")) { p.cas_path = c->str("path"); p.cas_kb = static_cast<int64_t>(c->num("kb", -1)); }
    if (auto* x = v.get("xcconfig")) { p.xc_path = x->str("path"); p.xc_caching = x->str("caching"); }
    if (auto* pl = v.get("plugin")) { p.plugin_path = pl->str("path"); p.plugin_source = pl->str("source"); p.plugin_version = pl->str("version"); }
    if (auto* e = v.get("eas")) { p.eas_path = e->str("path"); p.eas_version = e->str("version"); p.eas_plugin_version = e->str("plugin_version"); }
    if (auto* mb = v.get("macbuild")) { p.macbuild_path = mb->str("path"); p.macbuild = mb->boolean("exists", false); }
    return p;
}

// Heartbeats during the build (every 10 s): load and the adaptive memory figures.
struct Samples {
    int n = 0;
    double load_max = -1, load_sum = 0, load_last = -1;
    int64_t used_max = -1, allowance_min = -1, shrinks_first = -1, shrinks_last = -1;
    int pressure_max = -1;
    bool mem_active = false;
    std::set<std::pair<std::string, std::string>> archs;   // ("iphonesimulator", "arm64") seen in the build's intermediates
    void beat(const std::string& json) {
        mj::Value v;
        if (!mj::parse(json, v) || !v.is_obj()) return;
        if (auto* l = v.get("load"); l && l->is_arr() && !l->a.empty()) {
            const double x = l->a[0].n;
            ++n;
            load_sum += x;
            load_max = std::max(load_max, x);
            load_last = x;
        }
        const Memory m = parse_memory(v.get("memory"));
        if (m.present) {
            mem_active = mem_active || m.active;
            if (m.used_mib >= 0) used_max = std::max(used_max, m.used_mib);
            if (m.allowance_mib >= 0) allowance_min = allowance_min < 0 ? m.allowance_mib : std::min(allowance_min, m.allowance_mib);
            if (m.shrinks >= 0) { if (shrinks_first < 0) shrinks_first = m.shrinks; shrinks_last = m.shrinks; }
            pressure_max = std::max(pressure_max, m.pressure);
        }
    }
    double load_avg() const { return n ? load_sum / n : -1; }
};

// ---------------------------------------------------------------- diagnostics

struct Diag {
    std::string level;   // ok, info, warn, error
    std::string key;     // cache, arch, memory, load, panic, plugin, awake
    std::string text;
};

struct DiagInput {
    Probe before, after;              // after.ok false: no probe after the build
    LogStats log;
    Samples samples;
    bool fast = true;                 // --fast (MacBuild's default), not --no-fast
    int lease = -1;                   // 1 wsmd took the keep-awake lease, 0 it refused (an older wsmd), -1 not asked
    int memory_hold = -1;             // wsmd's "memory_hold" in GET /api/vm/busy, when it reports one
    std::string platform = "ios";
    int64_t start_ms = -1;
};

inline std::vector<Diag> diagnose(const DiagInput& in) {
    std::vector<Diag> d;
    const bool ios = in.platform.empty() || in.platform == "ios";
    // Xcode compilation cache
    if (ios) {
        const bool xc_on = in.before.xc_caching == "YES";
        const bool on = in.fast && xc_on && !in.log.caching_off_cmd;
        if (!on) {
            std::string why = !in.fast ? "--no-fast" : in.log.caching_off_cmd ? "COMPILATION_CACHE_ENABLE_CACHING=NO on the xcodebuild line"
                            : in.before.xc_path.empty() ? "MacBuild's fast.xcconfig was not found" : "COMPILATION_CACHE_ENABLE_CACHING is not YES in " + in.before.xc_path;
            d.push_back({"warn", "cache", "Xcode compile cache off (" + why + "): every file is compiled"});
        } else {
            const int64_t b = in.before.cas_kb, a = in.after.ok ? in.after.cas_kb : -1;
            std::string text = "Xcode compile cache on (COMPILATION_CACHE_ENABLE_CACHING = YES), CAS ";
            std::string level = "ok";
            const int hits = in.log.cache_hits, misses = in.log.cache_misses;
            if (b <= 0 && a > 0) { text += "created, " + fmt_kb(a) + ": a cold build, the next one reuses it"; level = "info"; }
            else if (b > 0 && a >= 0) {
                const int64_t grew = a - b;
                text += fmt_kb(b) + " -> " + fmt_kb(a) + " (" + (grew >= 0 ? "+" : "-") + fmt_kb(grew >= 0 ? grew : -grew) + ")";
                const bool mostly_new = grew > b / 4 && grew > 256 * 1024;
                if (hits + misses == 0) {
                    text += mostly_new ? ": mostly misses (much new output)" : ": warm (little new output)";
                    if (mostly_new) level = "warn";
                }
            } else {
                text += b >= 0 ? fmt_kb(b) + " before the build" : "size unknown";
            }
            if (hits + misses > 0) {
                const int pct = hits * 100 / (hits + misses);
                text += ", " + std::to_string(hits) + " hits / " + std::to_string(misses) + " misses (" + std::to_string(pct) + "%)";
                if (pct < 50 && b > 0) level = "warn";
            }
            d.push_back({level, "cache", text});
        }
    }
    // Architecture
    {
        const std::string& arch = in.before.arch;
        const bool intel = arch == "x86_64";
        const bool sim_arm64 = in.samples.archs.count({"iphonesimulator", "arm64"}) > 0 || in.log.arm64_sim_text;
        const bool sim_maybe_arm64 = in.log.sim_destination && !in.log.arch_override;
        if (arch.empty()) d.push_back({"info", "arch", "guest architecture unknown"});
        else if (!intel) d.push_back({"ok", "arch", "guest is " + arch});
        else if (ios && sim_arm64)
            d.push_back({"warn", "arch", "compiling arm64 simulator code on an Intel (x86_64) guest: about doubles Xcode time for a slice "
                                         "this Mac can't run. Build x86_64 only (ONLY_ACTIVE_ARCH=YES, or EXCLUDED_ARCHS[sdk=iphonesimulator*] = arm64)"});
        else if (ios && sim_maybe_arm64)
            d.push_back({"warn", "arch", "simulator build for generic/platform=iOS Simulator with no ARCHS override on an Intel guest: "
                                         "Xcode may compile arm64 too (not confirmed in the intermediates)"});
        else if (ios && (in.log.device_destination || in.samples.archs.count({"iphoneos", "arm64"})))
            d.push_back({"info", "arch", "device build: arm64 is the target, cross-compiled on this x86_64 guest (expected)"});
        else d.push_back({"ok", "arch", "guest is x86_64" + std::string(ios ? "; no arm64 simulator code seen" : "")});
    }
    // Memory: wsmd's hold if it reports one, else what the guest's adaptive memory did during the build
    {
        const Memory& m = in.before.memory;
        const bool active = in.samples.mem_active || m.active;
        const int64_t shrank = in.samples.shrinks_first >= 0 && in.samples.shrinks_last >= in.samples.shrinks_first
                                   ? in.samples.shrinks_last - in.samples.shrinks_first : -1;
        std::string tail;
        if (in.samples.used_max >= 0) tail += ", peak use " + fmt_kb(in.samples.used_max * 1024);
        if (in.samples.allowance_min >= 0) tail += ", lowest allowance " + fmt_kb(in.samples.allowance_min * 1024);
        if (in.memory_hold == 1) d.push_back({"ok", "memory", "memory hold active: adaptive memory held off during the build" + tail});
        else if (!m.present && !in.samples.mem_active) d.push_back({"info", "memory", "adaptive memory not running in macOS (no memory.json)"});
        else if (!active) d.push_back({"ok", "memory", "adaptive memory off: macOS keeps all its RAM" + tail});
        else if (shrank > 0)
            d.push_back({"warn", "memory", "no memory hold: adaptive memory shrank macOS " + std::to_string(shrank) + " time(s) during the build" + tail});
        else d.push_back({in.memory_hold == 0 ? "info" : "ok", "memory",
                          std::string(in.memory_hold == 0 ? "no memory hold, but " : "") + "adaptive memory did not shrink macOS during the build" + tail});
        if (in.samples.pressure_max >= 2) d.push_back({"warn", "memory", "memory pressure reached " + std::string(in.samples.pressure_max >= 4 ? "critical" : "warn") + " during the build"});
    }
    // Load
    {
        const int ncpu = in.before.ncpu;
        if (in.samples.n > 0) {
            char b[160];
            std::snprintf(b, sizeof b, "load average %.1f mean, %.1f peak (1 min) on %d CPU(s)", in.samples.load_avg(), in.samples.load_max, ncpu);
            const bool over = ncpu > 0 && in.samples.load_avg() > 1.5 * ncpu;
            d.push_back({over ? "warn" : "info", "load", std::string(b) + (over ? ": oversubscribed, more vCPUs or fewer parallel jobs would help" : "")});
        } else if (in.before.load1 >= 0) {
            char b[120];
            std::snprintf(b, sizeof b, "load average %.2f %.2f %.2f before the build (no samples during it)", in.before.load1, in.before.load5, in.before.load15);
            d.push_back({"info", "load", b});
        }
    }
    // Kernel panics: new *.panic reports, or macOS restarted
    {
        std::vector<std::string> fresh;
        if (in.after.ok) {
            for (auto& p : in.after.panics) {
                const bool known = std::any_of(in.before.panics.begin(), in.before.panics.end(), [&](auto& q) { return q.first == p.first; });
                if (!known || (in.start_ms >= 0 && p.second * 1000 >= in.start_ms)) fresh.push_back(p.first);
            }
        }
        const bool rebooted = in.after.ok && in.before.boot_s > 0 && in.after.boot_s > 0 && in.after.boot_s != in.before.boot_s;
        if (!fresh.empty()) {
            std::string t = "kernel panic during the build: ";
            for (size_t i = 0; i < fresh.size(); ++i) t += (i ? ", " : "") + fresh[i];
            d.push_back({"error", "panic", t + " (/Library/Logs/DiagnosticReports)"});
        } else if (rebooted) {
            d.push_back({"error", "panic", "macOS restarted during the build (no new .panic report)"});
        } else if (in.after.ok) {
            d.push_back({"ok", "panic", "no kernel panic"});
        } else {
            d.push_back({"info", "panic", "not checked (no probe after the build)"});
        }
    }
    // A stale local build plugin
    if (!in.before.plugin_path.empty()) {
        const std::string& want = in.before.eas_plugin_version;
        const std::string& have = in.before.plugin_version;
        const std::string where = in.before.plugin_source.empty() ? "" : " (set in " + in.before.plugin_source + ")";
        if (!want.empty() && !have.empty() && want != have)
            d.push_back({"warn", "plugin", "EAS_LOCAL_BUILD_PLUGIN_PATH" + where + " is eas-cli-local-build-plugin " + have + ", but eas-cli " +
                                               in.before.eas_version + " asks for " + want + ": update it or unset the variable"});
        else if (have.empty())
            d.push_back({"warn", "plugin", "EAS_LOCAL_BUILD_PLUGIN_PATH" + where + " = " + in.before.plugin_path + ": no eas-cli-local-build-plugin package found there"});
        else if (want.empty())
            d.push_back({"info", "plugin", "EAS_LOCAL_BUILD_PLUGIN_PATH" + where + " is plugin " + have + "; the version eas-cli asks for is unknown"});
        else d.push_back({"ok", "plugin", "local build plugin " + have + " matches eas-cli " + in.before.eas_version});
    }
    // Kept awake
    if (in.lease == 1) d.push_back({"ok", "awake", "macOS kept awake for the build (wsmd keep-awake lease)"});
    else if (in.lease == 0) d.push_back({"warn", "awake", "wsmd did not take the keep-awake lease (older wsmd?): macOS may pause after 3 idle minutes"});
    return d;
}

// ---------------------------------------------------------------- output

inline std::string pad(const std::string& s, size_t w, bool right = false) {
    size_t cols = 0;   // UTF-8 aware enough for "±"
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) ++cols;
    if (cols >= w) return s;
    return right ? std::string(w - cols, ' ') + s : s + std::string(w - cols, ' ');
}

// A live line when a stage ends: "[ 1:17] pre-EAS              1m 17s  +3s (last 1m 14s)"
inline std::string stage_line(int64_t elapsed_ms, const std::string& name, int64_t ms, int64_t prev_ms) {
    std::string o = "[" + pad(fmt_clock(elapsed_ms), 6, true) + "] " + pad(name, 26) + pad(fmt_duration(ms), 8, true);
    if (prev_ms >= 0 && ms >= 0) o += "  " + fmt_delta(ms - prev_ms) + " (last " + fmt_duration(prev_ms) + ")";
    return o;
}

// The live lines of a running build: after each log line, take() returns the stage lines that became complete
// (pre-EAS once the first phase starts; a phase once the next one starts or eas exits).
class LiveLines {
public:
    std::vector<std::string> take(const LogStats& st, int64_t start_ms, const Record* prev) {
        std::vector<std::string> o;
        const auto& ph = st.phases;
        auto elapsed = [&](int64_t at) { return start_ms >= 0 && at >= 0 ? at - start_ms : -1; };
        if (done_ == 0 && !ph.empty()) {
            const int64_t first = ph[0].at();
            o.push_back(stage_line(elapsed(first), "pre-EAS", start_ms >= 0 && first >= start_ms ? first - start_ms : -1, prev ? prev->row_ms("pre-EAS") : -1));
            done_ = 1;
        }
        while (done_ >= 1 && done_ <= ph.size()) {
            const size_t k = done_ - 1;
            const int64_t end = k + 1 < ph.size() ? ph[k + 1].at() : st.eas_end_ms;
            if (end < 0 && k + 1 >= ph.size()) break;   // the last phase runs until eas exits
            const int64_t at = ph[k].at();
            o.push_back(stage_line(elapsed(end), ph[k].name, at >= 0 && end >= at ? end - at : -1, prev ? prev->row_ms(ph[k].name) : -1));
            ++done_;
        }
        return o;
    }

private:
    size_t done_ = 0;   // 0: nothing printed; k: pre-EAS and phases [0, k-1) printed
};

// The status line while a phase runs: "... RUN_FASTLANE 6m 12s (last 13m 20s)  total 14m 40s  load 7.9"
inline std::string status_line(const LogStats& st, int64_t start_ms, int64_t now_ms, const Record* prev, double load) {
    std::string s = "... ";
    if (st.phases.empty()) s += "starting " + fmt_duration(start_ms >= 0 ? now_ms - start_ms : -1);
    else {
        const Phase& p = st.phases.back();
        s += p.name + " " + fmt_duration(p.at() >= 0 ? now_ms - p.at() : -1);
        const int64_t pm = prev ? prev->row_ms(p.name) : -1;
        if (pm >= 0) s += " (last " + fmt_duration(pm) + ")";
    }
    if (start_ms >= 0) s += "  total " + fmt_duration(now_ms - start_ms);
    if (load >= 0) {
        char l[32];
        std::snprintf(l, sizeof l, "  load %.1f", load);
        s += l;
    }
    return s;
}

inline std::string table(const Record& cur, const Record* prev) {
    std::string o = "  " + pad("stage", 26) + pad("time", 9, true) + pad("last", 9, true) + pad("delta", 10, true) + "\n";
    auto line = [&](const std::string& name, int64_t ms, int64_t pm) {
        o += "  " + pad(name, 26) + pad(fmt_duration(ms), 9, true) + pad(pm >= 0 ? fmt_duration(pm) : "", 9, true) +
             pad(pm >= 0 && ms >= 0 ? fmt_delta(ms - pm) : "", 10, true) + "\n";
    };
    for (auto& r : cur.rows) line(r.name, r.ms, prev ? prev->row_ms(r.name) : -1);
    if (prev)   // phases the last build had and this one hasn't
        for (auto& r : prev->rows)
            if (std::none_of(cur.rows.begin(), cur.rows.end(), [&](const Row& x) { return x.name == r.name; })) line(r.name + " (last only)", -1, r.ms);
    o += "  " + std::string(54, '-') + "\n";
    for (auto& g : group_order()) {
        const int64_t a = cur.group_ms(g), b = prev ? prev->group_ms(g) : -1;
        if (a >= 0 || b >= 0) line(g, a, b);
    }
    line("total", cur.total_ms(), prev ? prev->total_ms() : -1);
    return o;
}

inline std::string diag_text(const std::vector<Diag>& ds) {
    std::string o;
    for (auto& d : ds) o += "  " + pad(d.level, 6) + pad(d.key, 8) + d.text + "\n";
    return o;
}

inline std::string local_time(int64_t ms, int tz_offset_min) {   // "2026-12-14 10:00"
    if (ms < 0) return "-";
    const int64_t s = ms / 1000 + tz_offset_min * 60LL;
    int64_t days = s / 86400, rem = s % 86400;
    if (rem < 0) { rem += 86400; --days; }
    // civil_from_days
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    char b[96];
    std::snprintf(b, sizeof b, "%04lld-%02u-%02u %02lld:%02lld", static_cast<long long>(y + (m <= 2)), m, d,
                  static_cast<long long>(rem / 3600), static_cast<long long>(rem % 3600 / 60));
    return b;
}

inline std::string history_table(const std::vector<Record>& recs, int tz_offset_min) {
    std::string o = pad("started", 17) + pad("project", 14) + pad("profile", 13) + pad("status", 10) + pad("pre-EAS", 9, true) +
                    pad("pods", 9, true) + pad("bundle", 9, true) + pad("xcode", 9, true) + pad("total", 9, true) + "  id\n";
    for (auto& r : recs) {
        o += pad(local_time(r.started_ms, tz_offset_min), 17) + pad(r.project, 14) + pad(r.profile, 13) + pad(status_word(r.status), 10) +
             pad(fmt_duration(r.group_ms("pre-eas")), 9, true) + pad(fmt_duration(r.group_ms("pods")), 9, true) +
             pad(fmt_duration(r.group_ms("bundle")), 9, true) +
             pad(fmt_duration(r.group_ms(r.group_ms("gradle") >= 0 ? "gradle" : "xcode")), 9, true) + pad(fmt_duration(r.total_ms()), 9, true) +
             "  " + r.id + (r.source == "wsm" ? " *" : "") + "\n";
    }
    return o;
}

// ---------------------------------------------------------------- the JSON report (written by wsm build, read back for history)

inline std::string report_json(const Record& r, const Record* prev, const std::vector<Diag>& diags, const std::string& extra_fields = {}) {
    using mj::quote;
    auto num = [](int64_t v) { return v >= 0 ? std::to_string(v) : std::string("null"); };
    std::string o = "{\"schema\":\"wsm-build/1\",\"id\":" + quote(r.id) + ",\"project\":" + quote(r.project) + ",\"profile\":" + quote(r.profile) +
                    ",\"platform\":" + quote(r.platform) + ",\"status\":" + quote(r.status) + ",\"started_ms\":" + num(r.started_ms) +
                    ",\"finished_ms\":" + num(r.finished_ms) + ",\"total_ms\":" + num(r.total_ms()) + ",\"artifact\":" + quote(r.artifact) +
                    ",\"failure\":" + quote(r.failure) + ",\"stages\":[";
    for (size_t i = 0; i < r.rows.size(); ++i) {
        const int64_t pm = prev ? prev->row_ms(r.rows[i].name) : -1;
        o += std::string(i ? "," : "") + "{\"name\":" + quote(r.rows[i].name) + ",\"group\":" + quote(r.rows[i].group) + ",\"ms\":" + num(r.rows[i].ms) +
             ",\"previous_ms\":" + num(pm) + ",\"delta_ms\":" + (pm >= 0 && r.rows[i].ms >= 0 ? std::to_string(r.rows[i].ms - pm) : "null") + "}";
    }
    o += "],\"groups\":{";
    bool first = true;
    for (auto& g : group_order()) {
        const int64_t a = r.group_ms(g);
        if (a < 0) continue;
        o += std::string(first ? "" : ",") + quote(g) + ":" + std::to_string(a);
        first = false;
    }
    o += "},\"previous\":" + (prev ? "{\"id\":" + quote(prev->id) + ",\"total_ms\":" + num(prev->total_ms()) + "}" : std::string("null"));
    o += ",\"diagnostics\":[";
    for (size_t i = 0; i < diags.size(); ++i)
        o += std::string(i ? "," : "") + "{\"level\":" + quote(diags[i].level) + ",\"key\":" + quote(diags[i].key) + ",\"text\":" + quote(diags[i].text) + "}";
    o += "]";
    if (!extra_fields.empty()) o += "," + extra_fields;
    return o + "}";
}

inline bool record_from_report(const std::string& json, Record& r) {
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.str("schema") != "wsm-build/1") return false;
    r = Record{};
    r.source = "wsm";
    r.id = v.str("id");
    r.project = v.str("project");
    r.profile = v.str("profile");
    r.platform = v.str("platform");
    r.status = v.str("status");
    r.artifact = v.str("artifact");
    r.failure = v.str("failure");
    auto n = [](const mj::Value* x) { return x && x->t == mj::Value::T::Num ? static_cast<int64_t>(x->n) : int64_t(-1); };
    r.started_ms = n(v.get("started_ms"));
    r.finished_ms = n(v.get("finished_ms"));
    if (auto* st = v.get("stages"); st && st->is_arr())
        for (auto& s : st->a) r.rows.push_back(Row{s.str("name"), s.str("group"), n(s.get("ms"))});
    return !r.id.empty();
}

// ---------------------------------------------------------------- the driver's output lines: "##TAG <ms> <rest>"

struct Msg {
    std::string tag, rest;
    int64_t ms = -1;
};
inline bool parse_msg(std::string_view line, Msg& m) {
    if (!line.empty() && line.back() == '\n') line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.size() < 4 || line.substr(0, 2) != "##") return false;
    const size_t sp = line.find(' ');
    m.tag.assign(line.substr(2, sp == std::string_view::npos ? std::string_view::npos : sp - 2));
    m.rest.clear();
    m.ms = -1;
    if (m.tag.empty()) return false;
    if (sp == std::string_view::npos) return true;
    size_t i = sp + 1;
    int64_t v = 0;
    size_t d = 0;
    while (i < line.size() && line[i] >= '0' && line[i] <= '9') { v = v * 10 + (line[i] - '0'); ++i; ++d; }
    if (d == 0 || (i < line.size() && line[i] != ' ')) return false;
    m.ms = v;
    if (i < line.size()) m.rest.assign(line.substr(i + 1));
    return true;
}

// The project names MacBuild accepts in projects.conf, and nothing a shell or a path could misread.
inline bool project_ok(const std::string& p) {
    if (p.empty() || p.size() > 80 || p[0] == '-' || p[0] == '.') return false;
    for (unsigned char c : p)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

}  // namespace wsm::runtime::macbuild
