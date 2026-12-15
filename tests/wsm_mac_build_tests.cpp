// wsm build's pure half (wsm/mac_build.hpp) on fixture logs (tests/fixtures/mac_build), and the guest driver
// (wsm/mac_build_driver.hpp) end to end against a fake MacBuild where python3 is there (not on Windows).
//   wsm_mac_build_tests <repo root>
#include "wsm/mac_build.hpp"
#include "wsm/mac_build_driver.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#ifndef _WIN32
#include <unistd.h>
#endif

using namespace wsm::runtime::macbuild;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static std::string root;
static std::string slurp(const std::string& rel) {
    std::ifstream f(root + "/tests/fixtures/mac_build/" + rel, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
static std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : text) { if (c == '\n') { v.push_back(cur); cur.clear(); } else cur.push_back(c); }
    if (!cur.empty()) v.push_back(cur);
    return v;
}
static Record mac_record(const std::string& name) {
    Record r;
    CHECK(record_from_macbuild(slurp(name + "-meta.json"), lines_of(slurp(name + "-build.log")), r));
    return r;
}

static void test_time() {
    CHECK(iso8601_ms("1970-01-01T00:00:00Z") == 0);
    CHECK(iso8601_ms("2026-11-08T04:47:27-08:00") == iso8601_ms("2026-11-08T12:47:27Z"));
    CHECK(iso8601_ms("2026-11-08T04:47:27-0800") == iso8601_ms("2026-11-08T12:47:27+00:00"));
    CHECK(iso8601_ms("2026-11-08T12:47:27.250Z") - iso8601_ms("2026-11-08T12:47:27Z") == 250);
    CHECK(iso8601_ms("2026-11-08T12:47:27Z") == 1794142047000LL);
    CHECK(iso8601_ms("2026-11-08T04:47:27") == -1 && iso8601_ms("garbage") == -1 && iso8601_ms("2026-13-08T04:47:27Z") == -1);
    CHECK(iso8601_ms("2026-11-08T04:47:27Z trailing") == -1);
    CHECK(fmt_duration(4000) == "4s" && fmt_duration(77000) == "1m 17s" && fmt_duration(1440000) == "24m 00s" && fmt_duration(3720000) == "1h 02m");
    CHECK(fmt_duration(-1) == "-");
    CHECK(fmt_delta(3000) == "+3s" && fmt_delta(-65000) == "-1m 05s" && fmt_delta(200) == "\xC2\xB1" "0s");
    CHECK(fmt_clock(77000) == "1:17" && fmt_clock(3729000) == "1:02:09");
    CHECK(fmt_kb(2202010) == "2.1 GB" && fmt_kb(98304) == "96 MB");
    CHECK(parse_duration("2m 03s") == 123000 && parse_duration("45s") == 45000 && parse_duration("1h 2m") == 3720000);
    CHECK(parse_duration("") == -1 && parse_duration("3x") == -1 && parse_duration("12") == -1);
    CHECK(local_time(iso8601_ms("2026-12-14T18:00:00Z"), -480) == "2026-12-14 10:00");
}

static void test_lines() {
    std::string n;
    int64_t ms = 0;
    CHECK(strip_ansi("\x1b[34m[INSTALL_PODS]\x1b[39m Installing\r") == "[INSTALL_PODS] Installing");
    CHECK(strip_ansi("\x1b]0;title\x07ok") == "ok");
    CHECK(phase_token("[INSTALL_PODS] Installing pods", n) && n == "INSTALL_PODS");
    CHECK(phase_token("[PREBUILD] - Creating native directory", n) && n == "PREBUILD");
    CHECK(!phase_token("[WARN] something", n) && !phase_token("[CP] Check Pods Manifest.lock", n) && !phase_token("[CP-User] x", n));
    CHECK(phase_token("[10:09:30]: \xE2\x96\xB8 Compiling [WARN] [RUN_FASTLANE]", n) && n == "RUN_FASTLANE");
    CHECK(phase_stamp("[RUN_FASTLANE] 2026-12-14T10:08:51-08:00", n, ms) && n == "RUN_FASTLANE" && ms == iso8601_ms("2026-12-14T18:08:51Z"));
    CHECK(!phase_stamp("[RUN_FASTLANE] Running fastlane", n, ms) && !phase_stamp("[WARN] 2026-12-14T10:08:51-08:00", n, ms));
    CHECK(group_of("INSTALL_PODS") == "pods" && group_of("EAGER_BUNDLE") == "bundle" && group_of("RUN_FASTLANE") == "xcode" && group_of("PREBUILD") == "eas-other");
    Msg m;
    CHECK(parse_msg("##L 1765735200123 [INSTALL_PODS] Installing pods\n", m) && m.tag == "L" && m.ms == 1765735200123LL && m.rest == "[INSTALL_PODS] Installing pods");
    CHECK(parse_msg("##EXIT 5 0", m) && m.tag == "EXIT" && m.ms == 5 && m.rest == "0");
    CHECK(parse_msg("##L 7 ", m) && m.rest.empty());
    CHECK(!parse_msg("[INSTALL_PODS] x", m) && !parse_msg("##L abc x", m) && !parse_msg("##", m));
    CHECK(project_ok("notes") && project_ok("my-app_2.0") && !project_ok("-x") && !project_ok("a b") && !project_ok("a;b") && !project_ok("") && !project_ok("../x"));
}

static void test_history_records() {
    const Record w = mac_record("warm");
    CHECK(w.id == "20261214180000-notes" && w.project == "notes" && w.profile == "development" && w.status == "success" && w.source == "macbuild");
    CHECK(w.row_ms("pre-EAS") == 77000);
    CHECK(w.row_ms("INSTALL_PODS") == 190000 && w.row_ms("EAGER_BUNDLE") == 190000 && w.row_ms("RUN_FASTLANE") == 800000);
    CHECK(w.row_ms("PREPARE_ARTIFACTS") == 6000);   // from MacBuild's own "phase times" figure
    CHECK(w.row_ms("after EAS") == 33000);
    CHECK(w.total_ms() == 1440000);
    CHECK(w.group_ms("pre-eas") == 77000 && w.group_ms("pods") == 190000 && w.group_ms("bundle") == 190000 && w.group_ms("xcode") == 800000);
    CHECK(w.group_ms("eas-other") == 150000 && w.group_ms("after-eas") == 33000 && w.group_ms("gradle") == -1);
    // the [WARN] inside an Xcode line did not become a phase
    CHECK(w.row_ms("WARN") == -1 && w.rows.size() == 15);

    // no stamps in the log: the dashboard's meta.phases fill in
    const Record f = mac_record("failed");
    CHECK(f.status == "failed" && f.profile == "production" && f.failure == "Xcode build failed");
    CHECK(f.row_ms("pre-EAS") == 80000 && f.row_ms("RUN_FASTLANE") == 240000 && f.row_ms("after EAS") == 5000 && f.group_ms("bundle") == -1);

    // previous build: same project and profile, successful, older
    const Record p = mac_record("prev");
    std::vector<Record> all = {w, p, f};
    CHECK(previous_of(all, "notes", "development", w.id, w.started_ms) == &all[1]);
    CHECK(previous_of(all, "notes", "production", "", -1) == nullptr);   // the only production build failed
    CHECK(previous_of(all, "other", "", "", -1) == nullptr);
    CHECK(previous_of(all, "notes", "", "", -1) == &all[0]);

    // tables
    const std::string t = table(w, &p);
    CHECK(t.find("RUN_FASTLANE") != std::string::npos && t.find("13m 20s") != std::string::npos && t.find("13m 55s") != std::string::npos);
    CHECK(t.find("-35s") != std::string::npos);    // xcode 800 vs 835
    CHECK(t.find("+10s") != std::string::npos);    // pods 190 vs 180
    CHECK(t.find("total") != std::string::npos && t.find("24m 00s") != std::string::npos);
    const std::string h = history_table(merge_records({}, all), -480);
    CHECK(h.find("2026-12-15 09:00") < h.find("2026-12-14 10:00") && h.find("2026-12-14 10:00") < h.find("2026-12-13 09:00"));   // newest first
    CHECK(h.find("failed") != std::string::npos && h.find("3m 10s") != std::string::npos);
    CHECK(stage_line(267000, "INSTALL_PODS", 190000, 180000) == "[  4:27] INSTALL_PODS                3m 10s  +10s (last 3m 00s)");
    CHECK(stage_line(77000, "pre-EAS", 77000, -1) == "[  1:17] pre-EAS                     1m 17s");
}

static void test_report_roundtrip() {
    const Record w = mac_record("warm"), p = mac_record("prev");
    Record cur = w;
    cur.source = "wsm";
    cur.artifact = "/Users/dev/Desktop/notes-development.tar.gz";
    const std::vector<Diag> d = {{"warn", "arch", "arm64 \"sim\""}};
    const std::string j = report_json(cur, &p, d, "\"wsm\":{\"lease\":true}");
    wsm::runtime::mj::Value v;
    CHECK(wsm::runtime::mj::parse(j, v));
    CHECK(v.str("schema") == "wsm-build/1" && v.num("total_ms", 0) == 1440000);
    CHECK(v.get("groups") && v.get("groups")->num("xcode", 0) == 800000 && v.get("previous")->str("id") == p.id);
    const auto* st = v.get("stages");
    CHECK(st && st->is_arr() && st->a.size() == w.rows.size());
    bool saw = false;
    for (auto& s : st->a) if (s.str("name") == "RUN_FASTLANE") { saw = true; CHECK(s.num("delta_ms", 0) == -35000 && s.num("previous_ms", 0) == 835000); }
    CHECK(saw && v.get("diagnostics")->a.size() == 1 && v.get("wsm")->boolean("lease", false));
    Record back;
    CHECK(record_from_report(j, back) && back.source == "wsm" && back.id == w.id && back.total_ms() == 1440000 && back.group_ms("xcode") == 800000);
    CHECK(back.artifact == cur.artifact);
    CHECK(!record_from_report("{\"id\":\"x\"}", back) && !record_from_report("nope", back));
    // a wsm report and MacBuild's folder for the same build: one record, the report's
    const auto merged = merge_records({back}, {w, p});
    CHECK(merged.size() == 2 && merged[0].source == "wsm" && merged[1].id == p.id);
}

// A live run: lines arrive with the driver's ms, the stamps also present.
static void test_live_scan() {
    LogScanner sc;
    const int64_t t0 = iso8601_ms("2026-12-14T18:00:00Z");
    std::vector<size_t> started;
    int64_t t = t0;
    std::vector<std::pair<std::string, int64_t>> stamps;
    for (auto& l : lines_of(slurp("warm-build.log"))) {
        std::string n;
        int64_t sm;
        if (phase_stamp(l, n, sm)) stamps.emplace_back(n, sm);
    }
    for (auto& l : lines_of(slurp("warm-build.log"))) {
        std::string n;
        if (phase_token(l, n))   // the driver read a phase's first line 0.3 s after eas_pty's stamp
            for (auto& st : stamps) if (st.first == n) t = std::max(t, st.second + 300);
        if (auto k = sc.feed(l, t)) started.push_back(*k);
    }
    sc.feed_out("built: /Users/dev/Desktop/notes-development.tar.gz (41M) in 23 min", t + 30000);
    const LogStats& s = sc.stats();
    CHECK(started.size() == 13 && s.phases.size() == 13);
    CHECK(s.sim_destination && !s.device_destination && !s.arch_override && !s.caching_off_cmd);
    CHECK(s.cache_hits == 3 && s.cache_misses == 1 && s.failure.empty());
    CHECK(s.built == "/Users/dev/Desktop/notes-development.tar.gz (41M) in 23 min");
    CHECK(s.last_phase_ms == 6000 && s.eas_end_ms >= 0);
    // seen times win over stamps: RUN_FASTLANE 800 s
    const auto rows = rows_from(t0, s.phases, s.eas_end_ms, s.eas_end_ms + 33000);
    for (auto& r : rows) if (r.name == "RUN_FASTLANE") CHECK(r.ms == 800000);
    CHECK(rows.front().name == "pre-EAS" && rows.front().ms == 77300);

    // the live lines, fed line by line: pre-EAS when the first phase starts, each phase when the next one starts,
    // the last one once eas has exited
    {
        const Record prev = mac_record("prev");
        LogScanner live;
        LiveLines ll;
        std::vector<std::string> printed;
        int64_t lt = t0;
        bool checked_mid = false;
        for (auto& l : lines_of(slurp("warm-build.log"))) {
            std::string n;
            if (phase_token(l, n)) for (auto& st : stamps) if (st.first == n) lt = std::max(lt, st.second + 300);
            if (l.rfind("macbuild: phase times", 0) == 0) lt += 5700;   // eas exited 6 s after PREPARE_ARTIFACTS began
            live.feed(l, lt);
            for (auto& p : ll.take(live.stats(), t0, &prev)) printed.push_back(p);
            if (!checked_mid && live.stats().phases.size() == 12) {   // RUN_FASTLANE running
                checked_mid = true;
                CHECK(printed.size() == 12 && printed.back().find("EAGER_BUNDLE") != std::string::npos);
                CHECK(status_line(live.stats(), t0, lt + 372000, &prev, 7.94) == "... RUN_FASTLANE 6m 12s (last 13m 55s)  total 16m 13s  load 7.9");
            }
        }
        CHECK(checked_mid && printed.size() == 14);
        CHECK(printed[0] == "[  1:17] pre-EAS                     1m 17s  +3s (last 1m 14s)");
        CHECK(printed[9] == "[  6:49] INSTALL_PODS                3m 10s  +10s (last 3m 00s)");
        CHECK(printed[12] == "[ 23:21] RUN_FASTLANE               13m 20s  -35s (last 13m 55s)");
        CHECK(printed[13] == "[ 23:27] PREPARE_ARTIFACTS               6s  \xC2\xB1" "0s (last 6s)");
        CHECK(ll.take(live.stats(), t0, &prev).empty());   // nothing twice
        CHECK(status_line(LogStats{}, t0, t0 + 5000, nullptr, -1) == "... starting 5s  total 5s");
    }

    LogScanner f;
    for (auto& l : lines_of(slurp("failed-build.log"))) f.feed(l, -1);
    CHECK(f.stats().device_destination && !f.stats().sim_destination);
    CHECK(f.stats().failure.find("has no member 'syncNow'") != std::string::npos);
}

static Probe probe(const std::string& extra) {
    const std::string j = "{\"now_ms\":1765735200000,\"boot_s\":1765700000,\"arch\":\"x86_64\",\"cpu\":\"Intel Xeon\",\"arm64_capable\":0,\"ncpu\":8,"
                          "\"load\":[0.5,0.4,0.3],\"panics\":[[\"Kernel-2026-12-01-101010.panic\",1764583810]],"
                          "\"memory\":{\"enabled\":true,\"active\":true,\"used_mib\":3000,\"allowance_mib\":4500,\"total_mib\":10240,\"shrinks\":7,\"grows\":3,\"pressure\":1},"
                          "\"cas\":{\"path\":\"/Users/dev/.cache/macbuild/xcode-cache\",\"kb\":2202010},"
                          "\"xcconfig\":{\"path\":\"/Users/dev/.macbuild/lib/fast.xcconfig\",\"caching\":\"YES\"},"
                          "\"eas\":{\"path\":\"/usr/local/bin/eas\",\"version\":\"16.4.0\",\"plugin_version\":\"16.4.0\"},"
                          "\"macbuild\":{\"path\":\"/Users/dev/.macbuild/bin/macbuild\",\"exists\":true}" + extra + "}";
    Probe p = parse_probe(j);
    CHECK(p.ok);
    return p;
}
static const Diag* find(const std::vector<Diag>& ds, const std::string& key) {
    for (auto& d : ds) if (d.key == key) return &d;
    return nullptr;
}

static Diag dg(const DiagInput& in, const std::string& key) {
    const auto ds = diagnose(in);
    const Diag* d = find(ds, key);
    return d ? *d : Diag{"none", key, ""};
}

static void test_diagnostics() {
    DiagInput in;
    in.before = probe("");
    CHECK(in.before.arch == "x86_64" && in.before.ncpu == 8 && in.before.memory.shrinks == 7 && in.before.cas_kb == 2202010 && in.before.panics.size() == 1);
    in.after = in.before;
    in.after.cas_kb = 2202010 + 98304;
    in.start_ms = 1765735200000LL;
    LogScanner sc;
    for (auto& l : lines_of(slurp("warm-build.log"))) sc.feed(l, -1);
    in.log = sc.stats();
    in.lease = 1;
    in.samples.beat("{\"load\":[9.0,7,5],\"memory\":{\"active\":true,\"used_mib\":6100,\"allowance_mib\":8000,\"shrinks\":7,\"pressure\":1}}");
    in.samples.beat("{\"load\":[11.0,8,6],\"memory\":{\"active\":true,\"used_mib\":7100,\"allowance_mib\":7500,\"shrinks\":9,\"pressure\":2}}");
    in.samples.archs.insert({"iphonesimulator", "arm64"});
    in.samples.archs.insert({"iphonesimulator", "x86_64"});
    auto ds = diagnose(in);
    const Diag* c = find(ds, "cache");
    CHECK(c && c->level == "ok" && c->text.find("2.1 GB -> 2.2 GB (+96 MB)") != std::string::npos && c->text.find("3 hits / 1 misses (75%)") != std::string::npos);
    const Diag* a = find(ds, "arch");
    CHECK(a && a->level == "warn" && a->text.find("arm64 simulator") != std::string::npos);
    const Diag* m = find(ds, "memory");
    CHECK(m && m->level == "warn" && m->text.find("shrank macOS 2 time(s)") != std::string::npos && m->text.find("peak use 6.9 GB") != std::string::npos);
    CHECK(std::count_if(ds.begin(), ds.end(), [](const Diag& d) { return d.key == "memory"; }) == 2);   // and the pressure warning
    const Diag* l = find(ds, "load");
    CHECK(l && l->level == "info" && l->text.find("10.0 mean, 11.0 peak") != std::string::npos);
    CHECK(find(ds, "panic") && find(ds, "panic")->level == "ok");
    CHECK(!find(ds, "plugin"));   // EAS_LOCAL_BUILD_PLUGIN_PATH unset: nothing to say
    CHECK(find(ds, "awake") && find(ds, "awake")->level == "ok");

    // wsmd reports a memory hold; adaptive memory still counted shrinks: the hold wins (it is what was asked)
    in.memory_hold = 1;
    CHECK(dg(in, "memory").level == "ok" && dg(in, "memory").text.find("memory hold active") == 0);
    in.memory_hold = -1;

    // a new panic report, and a restart without one
    in.after.panics.push_back({"Kernel-2026-12-14-101500.panic", 1765735800});
    const Diag p = dg(in, "panic");
    CHECK(p.level == "error" && p.text.find("Kernel-2026-12-14-101500.panic") != std::string::npos && p.text.find("Kernel-2026-12-01") == std::string::npos);
    in.after.panics = in.before.panics;
    in.after.boot_s = in.before.boot_s + 900;
    CHECK(dg(in, "panic").text.find("restarted") != std::string::npos);
    in.after.boot_s = in.before.boot_s;

    // cold cache, caching off, too many misses
    in.before.cas_kb = 0;
    CHECK(dg(in, "cache").text.find("created") != std::string::npos);
    in.fast = false;
    CHECK(dg(in, "cache").level == "warn" && dg(in, "cache").text.find("--no-fast") != std::string::npos);
    in.fast = true;
    in.before.cas_kb = 2202010;
    in.log.cache_hits = 1;
    in.log.cache_misses = 9;
    CHECK(dg(in, "cache").level == "warn");
    in.log.cache_hits = in.log.cache_misses = 0;
    in.after.cas_kb = in.before.cas_kb + 1500000;   // grew by 1.4 GB, no remarks: mostly misses
    CHECK(dg(in, "cache").level == "warn" && dg(in, "cache").text.find("mostly misses") != std::string::npos);

    // arch: Apple silicon guest; Intel device build; simulator with no evidence either way
    Samples none;
    in.samples = none;
    in.before.arch = "arm64";
    CHECK(dg(in, "arch").level == "ok");
    in.before.arch = "x86_64";
    LogScanner fsc;
    for (auto& l : lines_of(slurp("failed-build.log"))) fsc.feed(l, -1);
    in.log = fsc.stats();
    CHECK(dg(in, "arch").level == "info" && dg(in, "arch").text.find("device build") == 0);
    in.log = sc.stats();
    CHECK(dg(in, "arch").level == "warn" && dg(in, "arch").text.find("not confirmed") != std::string::npos);
    in.log.arch_override = true;
    CHECK(dg(in, "arch").level == "ok");

    // stale plugin
    in.before.plugin_path = "/Users/dev/eas-build/packages/local-build-plugin/bin/run";
    in.before.plugin_source = "~/.config/macbuild/env";
    in.before.plugin_version = "1.0.141";
    in.before.eas_plugin_version = "16.4.0";
    const Diag pl = dg(in, "plugin");
    CHECK(pl.level == "warn" && pl.text.find("1.0.141") != std::string::npos && pl.text.find("asks for 16.4.0") != std::string::npos);
    in.before.plugin_version = "16.4.0";
    CHECK(dg(in, "plugin").level == "ok");
    in.before.plugin_version.clear();
    CHECK(dg(in, "plugin").level == "warn" && dg(in, "plugin").text.find("no eas-cli-local-build-plugin") != std::string::npos);

    // the lease, adaptive memory off, no samples
    in.lease = 0;
    CHECK(dg(in, "awake").level == "warn");
    in.before.memory = Memory{};
    CHECK(dg(in, "memory").level == "info");
    CHECK(dg(in, "load").text.find("before the build") != std::string::npos);
    CHECK(diag_text({{"warn", "arch", "x"}}) == "  warn  arch    x\n");
}

// ------------------------------------------------------------------ the driver, end to end (POSIX with python3)
#ifndef _WIN32
namespace fs = std::filesystem;
static void write(const fs::path& p, const std::string& s, bool exec = false) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
    if (exec) fs::permissions(p, fs::perms::owner_all | fs::perms::group_read | fs::perms::others_read);
}
static void sh(const std::string& cmd) { if (std::system(cmd.c_str()) == -1) std::cerr << "could not run: " << cmd << "\n"; }
static std::string run(const std::string& cmd) {
    std::string out;
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    pclose(f);
    return out;
}

static void test_driver() {
    if (std::system("python3 -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1") != 0) {
        std::cout << "driver test skipped: no python3 >= 3.8\n";
        return;
    }
    const char* tmp = std::getenv("TMPDIR");
    const fs::path home = fs::path(tmp ? tmp : "/tmp") / ("wsm-mac-build-" + std::to_string(::getpid()));
    fs::remove_all(home);
    const fs::path driver = home / "driver.py";
    write(driver, std::string(driver_py()));
    write(home / ".macbuild/lib/fast.xcconfig", "COMPILATION_CACHE_ENABLE_CACHING = YES\nCOMPILATION_CACHE_CAS_PATH = $(HOME)/.cache/macbuild/xcode-cache\n");
    write(home / ".cache/macbuild/xcode-cache/v1/blob", std::string(8192, 'x'));
    write(home / "memory.json", "{\"enabled\":true,\"active\":true,\"used_mib\":3000,\"allowance_mib\":4500,\"shrinks\":4,\"pressure\":1}");
    // a past build of the project (and one of another)
    write(home / ".local/share/macbuild/builds/20261213170000-notes/meta.json", slurp("prev-meta.json"));
    write(home / ".local/share/macbuild/builds/20261213170000-notes/build.log", slurp("prev-build.log"));
    write(home / ".local/share/macbuild/builds/20261212170000-other/meta.json", "{\"id\":\"20261212170000-other\",\"project\":\"other\",\"status\":\"success\",\"startedAt\":1}");
    // eas-cli and a stale local build plugin
    write(home / "npm/lib/node_modules/eas-cli/package.json", "{\"name\":\"eas-cli\",\"version\":\"16.4.0\"}");
    write(home / "npm/lib/node_modules/eas-cli/build/build/local.js", "const PLUGIN_PACKAGE_NAME = 'eas-cli-local-build-plugin';\nconst PLUGIN_PACKAGE_VERSION = '16.4.0';\n");
    write(home / "npm/lib/node_modules/eas-cli/bin/run", "#!/bin/sh\n", true);
    fs::create_directories(home / "npm/bin");
    fs::create_symlink(home / "npm/lib/node_modules/eas-cli/bin/run", home / "npm/bin/eas");
    write(home / "plugin/package.json", "{\"name\":\"eas-cli-local-build-plugin\",\"version\":\"1.0.141\"}");
    write(home / "plugin/bin/run", "#!/bin/sh\n", true);
    write(home / ".config/macbuild/env", "export EAS_LOCAL_BUILD_PLUGIN_PATH=\"$HOME/plugin/bin/run\"\n");
    // A fake MacBuild: records itself like history.mjs does, writes phases with eas_pty's stamps, makes intermediates.
    write(home / ".macbuild/bin/macbuild", R"SH(#!/bin/bash
set -u
NAME=$1; shift; PROFILE=development; OUT=""
while [ $# -gt 0 ]; do case "$1" in --profile) PROFILE=$2; shift;; --output) OUT=$2; shift;; esac; shift; done
ID="20261215180000-$NAME"; D="$HOME/.local/share/macbuild/builds/$ID"; mkdir -p "$D"; LOG="$D/build.log"; : > "$LOG"
now() { python3 -c 'import time; print(int(time.time()*1000))'; }
printf '{"id":"%s","project":"%s","profile":"%s","platform":"ios","status":"running","startedAt":%s,"pid":%s}' "$ID" "$NAME" "$PROFILE" "$(now)" "$$" > "$D/meta.json"
trap 'printf "{\"id\":\"%s\",\"project\":\"%s\",\"profile\":\"%s\",\"platform\":\"ios\",\"status\":\"cancelled\",\"startedAt\":1,\"finishedAt\":%s,\"pid\":%s}" "$ID" "$NAME" "$PROFILE" "$(now)" "$$" > "$D/meta.json"; exit 130' INT
echo "building $NAME for ios ($PROFILE) on this Mac, log: $LOG"
sleep 0.4
for ph in SETUP_WORKINGDIR INSTALL_PODS EAGER_BUNDLE RUN_FASTLANE PREPARE_ARTIFACTS; do
  echo "[$ph] working" >> "$LOG"; echo "[$ph] $(date +%Y-%m-%dT%H:%M:%S%z)" >> "$LOG"
  if [ $ph = RUN_FASTLANE ]; then
    echo "[$ph] \$ set -o pipefail && xcodebuild -workspace ./a.xcworkspace -destination 'generic/platform=iOS Simulator' archive" >> "$LOG"
    I="$HOME/.cache/macbuild/work-$NAME-ios-$PROFILE/build/ios/build/Build/Intermediates.noindex/a.build/Debug-iphonesimulator/a.build/Objects-normal"
    mkdir -p "$I/arm64" "$I/x86_64"
    [ "$NAME" = slow ] && { sleep 30 & wait $!; }
  fi
  sleep 0.3
done
echo "macbuild: phase times" >> "$LOG"
[ -n "$OUT" ] && echo app > "$OUT"
echo "built: ${OUT:-x} (4K) in 0 min"
printf '{"id":"%s","project":"%s","profile":"%s","platform":"ios","status":"success","startedAt":1,"finishedAt":%s,"pid":%s}' "$ID" "$NAME" "$PROFILE" "$(now)" "$$" > "$D/meta.json"
)SH", true);
    const std::string env = "cd / && HOME='" + home.string() + "' PATH='" + (home / "npm/bin").string() + ":/usr/bin:/bin' WSM_BUILD_BEAT_S=0.3 WSM_MEMORY_JSON='" + (home / "memory.json").string() + "' ";
    const std::string py = "python3 '" + driver.string() + "' ";

    // probe
    const std::string po = run(env + py + "probe");
    Msg m;
    Probe pr;
    for (auto& l : lines_of(po)) if (parse_msg(l, m) && m.tag == "PROBE") pr = parse_probe(m.rest);
    CHECK(pr.ok && pr.macbuild && pr.xc_caching == "YES" && pr.cas_kb >= 8 && pr.cas_path.find(".cache/macbuild/xcode-cache") != std::string::npos);
    CHECK(pr.memory.present && pr.memory.shrinks == 4 && pr.ncpu > 0 && pr.load1 >= 0 && !pr.arch.empty());
    CHECK(pr.eas_version == "16.4.0" && pr.eas_plugin_version == "16.4.0");
    CHECK(pr.plugin_version == "1.0.141" && pr.plugin_source == "~/.config/macbuild/env" && pr.plugin_path.find("plugin/bin/run") != std::string::npos);
    if (!pr.ok) std::cerr << po;

    // history, filtered by project
    std::vector<Record> recs;
    for (auto& l : lines_of(run(env + py + "history notes 20"))) {
        if (!parse_msg(l, m) || m.tag != "H") continue;
        wsm::runtime::mj::Value v;
        CHECK(wsm::runtime::mj::parse(m.rest, v));
        std::vector<std::string> marks;
        if (auto* mk = v.get("marks"); mk && mk->is_arr()) for (auto& x : mk->a) marks.push_back(x.s);
        std::string meta;
        if (auto* mt = v.get("meta")) meta = mt->s;
        Record r;
        if (record_from_macbuild(meta, marks, r)) recs.push_back(r);
    }
    CHECK(recs.size() == 1 && recs[0].id == "20261213170000-notes" && recs[0].row_ms("RUN_FASTLANE") == 835000 && recs[0].total_ms() == 1459000);

    // a build
    const std::string out = run(env + py + "run '" + (home / ".macbuild/bin/macbuild").string() + "' notes --profile development --output '" + (home / "app.tar.gz").string() + "'");
    LogScanner sc;
    Samples samples;
    std::string id, exit_code;
    int64_t start = -1;
    int beats = 0;
    for (auto& l : lines_of(out)) {
        if (!parse_msg(l, m)) continue;
        if (m.tag == "L") sc.feed(m.rest, m.ms);
        else if (m.tag == "O") sc.feed_out(m.rest, m.ms);
        else if (m.tag == "ID") {
            wsm::runtime::mj::Value v;
            CHECK(wsm::runtime::mj::parse(m.rest, v));
            id = v.str("id");
            if (auto* mt = v.get("meta")) start = static_cast<int64_t>(mt->num("startedAt", -1));
        } else if (m.tag == "HB") { samples.beat(m.rest); ++beats; }
        else if (m.tag == "ARCH") { const size_t sp = m.rest.find(' '); samples.archs.insert({m.rest.substr(0, sp), m.rest.substr(sp + 1)}); }
        else if (m.tag == "EXIT") exit_code = m.rest;
    }
    CHECK(id == "20261215180000-notes" && exit_code == "0" && start > 0);
    const LogStats& s = sc.stats();
    CHECK(s.phases.size() == 5 && s.phases[3].name == "RUN_FASTLANE" && s.sim_destination);
    CHECK(s.phases[1].stamp_ms > 0 && s.phases[1].seen_ms > 0 && s.eas_end_ms > 0);
    CHECK(s.built.find("app.tar.gz") != std::string::npos);
    const auto rows = rows_from(start, s.phases, s.eas_end_ms, s.eas_end_ms + 10);
    CHECK(rows.size() == 7 && rows[0].ms >= 300 && rows[0].ms < 5000);   // pre-EAS: the fake's 0.4 s sleep
    for (auto& r : rows) CHECK(r.ms >= 0 && r.ms < 10000);
    CHECK(beats >= 1);
    CHECK(samples.archs.count({"iphonesimulator", "arm64"}) == 1 && samples.archs.count({"iphonesimulator", "x86_64"}) == 1);
    if (exit_code != "0") std::cerr << out;

    // attach to a running build after a lost connection, skipping lines already read; and cancel
    const std::string bg = env + py + "run '" + (home / ".macbuild/bin/macbuild").string() + "' slow > '" + (home / "slow.out").string() + "' 2>&1 &";
    sh(bg);
    std::string slow_id, slow_pid;
    for (int i = 0; i < 100 && slow_id.empty(); ++i) {
        sh("sleep 0.1");
        std::ifstream f(home / "slow.out");
        std::string l;
        while (std::getline(f, l))
            if (parse_msg(l, m) && m.tag == "ID") {
                wsm::runtime::mj::Value v;
                if (wsm::runtime::mj::parse(m.rest, v)) { slow_id = v.str("id"); slow_pid = std::to_string(static_cast<long long>(v.num("pid", 0))); }
            }
    }
    CHECK(slow_id == "20261215180000-slow" && slow_pid != "0");
    sh("sleep 2");
    const std::string att = run(env + "timeout 5 " + py + "attach " + slow_id + " 2 0");
    bool saw_l = false, saw_first = false;
    for (auto& l : lines_of(att)) if (parse_msg(l, m) && m.tag == "L") { saw_l = true; if (m.rest.find("[SETUP_WORKINGDIR] working") != std::string::npos) saw_first = true; }
    CHECK(saw_l && !saw_first);   // the first two log lines were skipped
    CHECK(run(env + py + "cancel " + slow_pid).find("##CANCEL") != std::string::npos);
    std::string slow_exit;
    for (int i = 0; i < 100 && slow_exit.empty(); ++i) {
        sh("sleep 0.1");
        std::ifstream f(home / "slow.out");
        std::string l;
        while (std::getline(f, l)) if (parse_msg(l, m) && m.tag == "EXIT") slow_exit = m.rest;
    }
    CHECK(slow_exit == "130");
    if (slow_exit != "130") { std::ifstream f(home / "slow.out"); std::cerr << f.rdbuf(); }
    CHECK(run(env + py + "cancel 1").find("##CANCEL") == std::string::npos);   // pid 1 isn't a MacBuild build
    // MacBuild missing
    CHECK(run(env + py + "run /nonexistent/macbuild notes").find("##ERR") != std::string::npos);
    fs::remove_all(home);
}
#endif

int main(int argc, char** argv) {
    root = argc > 1 ? argv[1] : ".";
    if (slurp("warm-meta.json").empty()) { std::cerr << "fixtures not found under " << root << "/tests/fixtures/mac_build\n"; return 1; }
    test_time();
    test_lines();
    test_history_records();
    test_report_roundtrip();
    test_live_scan();
    test_diagnostics();
    CHECK(std::string(driver_py()).size() > 1000);
#ifndef _WIN32
    test_driver();
#endif
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_mac_build_tests: ok\n";
    return 0;
}
