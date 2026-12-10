// Mac Mode (docs/mac-mode.md), the pure part: service trimming plan, protected services, the state file round trip,
// restore plan, configuration parsing, and the VM size of a Mac Mode start. No Windows needed.
#include "wsm/mac_mode.hpp"

#include <iostream>
#include <string>
#include <vector>

using namespace wsm::macmode;
namespace prof = wsm::runtime::profiles;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++failures; } } while (0)

static const Decision* find(const std::vector<Decision>& v, const std::string& n) {
    for (auto& d : v) if (d.name == n) return &d;
    return nullptr;
}

static void test_glob_and_patterns() {
    CHECK(glob_match("Xbox*", "XboxGipSvc"));
    CHECK(glob_match("xbox*", "XBOXNETAPISVC"));          // case-insensitive, like the SCM
    CHECK(!glob_match("Xbox*", "XblAuthManager"));
    CHECK(glob_match("OneSyncSvc*", "OneSyncSvc_4a2b1"));
    CHECK(glob_match("W?Search", "WSSearch") && !glob_match("W?Search", "WSearch"));
    CHECK(glob_match("*", "anything"));
    CHECK(glob_match("a*b*c", "aXXbYYc") && !glob_match("a*b*c", "aXXbYY"));
    CHECK(valid_pattern("SysMain") && valid_pattern("Xbox*") && valid_pattern("MSSQL$SQLEXPRESS") && valid_pattern("NVDisplay.ContainerLocalSystem"));
    CHECK(!valid_pattern("*") && !valid_pattern("**?") && !valid_pattern(""));      // "everything" is refused
    CHECK(!valid_pattern("Sys Main") && !valid_pattern("a;b") && !valid_pattern("..\\x") && !valid_pattern("a\"b"));
    CHECK(!valid_pattern(std::string(257, 'a')));
}

static void test_protected_list() {
    for (const char* n : {"WinDefend", "Sense", "WdNisSvc", "SecurityHealthService", "mpssvc", "BFE", "RpcSs", "Dhcp", "Dnscache",
                          "Schedule", "EventLog", "wuauserv", "UsoSvc", "WaaSMedicSvc", "NVDisplay.ContainerLocalSystem", "nvlddmkm",
                          "HvHost", "vmcompute", "Audiosrv", "AudioEndpointBuilder", "UsbDk", "WSMBus", "windefend"})
        CHECK(is_protected(n));
    for (const char* n : {"SysMain", "WSearch", "Spooler", "DiagTrack", "XblAuthManager", "NvContainerLocalSystem", "NvTelemetryContainer"})
        CHECK(!is_protected(n));
    // No default stop pattern may name a protected service (the lists must not fight).
    for (const auto& p : default_stop_patterns()) CHECK(!is_protected(p));
}

static std::vector<ServiceInfo> machine() {
    return {
        {"SysMain", kStartAuto, false, true, false},
        {"WSearch", kStartAuto, true, true, false},
        {"Spooler", kStartAuto, false, true, false},
        {"DiagTrack", kStartAuto, false, true, false},
        {"XblAuthManager", kStartDemand, false, false, false},
        {"XboxGipSvc", kStartDemand, false, true, false},
        {"XboxNetApiSvc", kStartDisabled, false, false, false},
        {"NvContainerLocalSystem", kStartAuto, false, true, false},
        {"NVDisplay.ContainerLocalSystem", kStartAuto, false, true, false},
        {"WinDefend", kStartAuto, false, true, false},
        {"Dhcp", kStartAuto, false, true, false},
        {"Fax", kStartDemand, false, false, false},
        {"MyBackupAgent", kStartAuto, false, true, false},
        {"xboxdrv", kStartSystem, false, true, true},     // a driver that a wide pattern would match
        {"OneSyncSvc_4a2b1", kStartAuto, true, true, false},
    };
}

static void test_plan_trim() {
    ServiceConfig cfg;
    auto plan = plan_trim(machine(), cfg);
    auto kind = [&](const char* n) { auto* d = find(plan, n); return d ? d->kind : static_cast<Decision::Kind>(-1); };
    CHECK(kind("SysMain") == Decision::Trim);
    CHECK(kind("WSearch") == Decision::Trim);
    CHECK(kind("Spooler") == Decision::Trim);
    CHECK(kind("DiagTrack") == Decision::Trim);
    CHECK(kind("XboxGipSvc") == Decision::Trim);
    CHECK(kind("XblAuthManager") == Decision::Trim);       // stopped already, but Disabled for the session (mode disable)
    CHECK(kind("XboxNetApiSvc") == Decision::SkipAlreadyOff);
    CHECK(kind("NvContainerLocalSystem") == Decision::Trim);
    CHECK(kind("xboxdrv") == Decision::SkipDriver);
    CHECK(!find(plan, "OneSyncSvc_4a2b1"));               // per-user service templates are not in the defaults
    CHECK(!find(plan, "NVDisplay.ContainerLocalSystem"));   // not named by any list: not even mentioned
    CHECK(!find(plan, "WinDefend") && !find(plan, "Dhcp") && !find(plan, "MyBackupAgent"));
    const Decision* ws = find(plan, "WSearch");
    CHECK(ws && ws->prev_start == kStartAuto && ws->prev_delayed && ws->was_running);
    for (size_t i = 1; i < plan.size(); ++i) CHECK(plan[i - 1].name < plan[i].name);

    // The user's lists: protection beats -StopServices; -KeepServices beats the defaults.
    cfg.stop = {"WinDefend", "Dhcp", "MyBackupAgent", "NVDisplay*"};
    cfg.keep = {"Spooler", "Xbox*"};
    plan = plan_trim(machine(), cfg);
    CHECK(kind("WinDefend") == Decision::SkipProtected);
    CHECK(kind("Dhcp") == Decision::SkipProtected);
    CHECK(kind("NVDisplay.ContainerLocalSystem") == Decision::SkipProtected);
    CHECK(kind("MyBackupAgent") == Decision::Trim);
    CHECK(kind("Spooler") == Decision::SkipKept);
    CHECK(kind("XboxGipSvc") == Decision::SkipKept);
    CHECK(kind("SysMain") == Decision::Trim);

    // Without defaults only the user's list counts; "stop" mode leaves stopped services alone.
    ServiceConfig only;
    only.use_defaults = false;
    only.mode = "stop";
    only.stop = {"SysMain", "XblAuthManager"};
    plan = plan_trim(machine(), only);
    CHECK(plan.size() == 2);
    CHECK(kind("SysMain") == Decision::Trim);
    CHECK(kind("XblAuthManager") == Decision::SkipAlreadyOff);
}

static void test_state_round_trip_and_merge() {
    ServiceConfig cfg;
    const auto plan = plan_trim(machine(), cfg);
    State s = merge_trim(nullptr, plan, "disable", "2026-12-10T10:00:00Z");
    CHECK(s.mode == "disable" && s.started == "2026-12-10T10:00:00Z");
    size_t trims = 0;
    for (auto& d : plan) trims += d.kind == Decision::Trim;
    CHECK(s.services.size() == trims);

    State back;
    std::string err;
    CHECK(parse_state(state_json(s), back, err));
    CHECK(back.services.size() == s.services.size());
    for (size_t i = 0; i < s.services.size() && i < back.services.size(); ++i) {
        CHECK(back.services[i].name == s.services[i].name);
        CHECK(back.services[i].start_type == s.services[i].start_type);
        CHECK(back.services[i].delayed_auto == s.services[i].delayed_auto);
        CHECK(back.services[i].was_running == s.services[i].was_running);
    }
    CHECK(back.started == s.started && back.mode == s.mode);

    // A second trim (logon task and launcher both run it, or a crash) sees the services already Disabled and stopped.
    // The originals from the first trim must survive.
    std::vector<ServiceInfo> after = machine();
    for (auto& m : after) if (m.name == "SysMain" || m.name == "WSearch") { m.start_type = kStartDisabled; m.running = false; }
    after.push_back({"Fax", kStartDemand, false, true, false});   // Fax started meanwhile
    State twice = merge_trim(&back, plan_trim(after, cfg), "disable", "later");
    CHECK(twice.started == s.started);
    for (auto& v : twice.services) {
        if (v.name == "SysMain") CHECK(v.start_type == kStartAuto && v.was_running);
        if (v.name == "WSearch") CHECK(v.start_type == kStartAuto && v.delayed_auto && v.was_running);
    }
    int sysmain = 0;
    for (auto& v : twice.services) sysmain += v.name == "SysMain";
    CHECK(sysmain == 1);

    // Broken or hostile files are refused as a whole.
    CHECK(!parse_state("", back, err));
    CHECK(!parse_state("{\"version\":2,\"services\":[]}", back, err));
    CHECK(!parse_state("{\"version\":1}", back, err));
    CHECK(!parse_state("{\"version\":1,\"services\":[{\"name\":\"a b\",\"start_type\":2}]}", back, err));
    CHECK(!parse_state("{\"version\":1,\"services\":[{\"name\":\"Xbox*\",\"start_type\":2}]}", back, err));
    CHECK(!parse_state("{\"version\":1,\"services\":[{\"name\":\"SysMain\",\"start_type\":9}]}", back, err));
    CHECK(parse_state("{\"version\":1,\"services\":[]}", back, err) && back.services.empty());
}

static void test_restore_plan() {
    State s;
    s.services = {
        {"SysMain", kStartAuto, false, true},
        {"WSearch", kStartAuto, true, true},
        {"XblAuthManager", kStartDemand, false, false},
        {"Gone", kStartAuto, false, true},
        {"WinDefend", kStartDisabled, false, false},   // a tampered entry: never acted on
        {"Spooler", kStartAuto, false, true},
    };
    std::vector<ServiceInfo> now = {
        {"SysMain", kStartDisabled, false, false, false},
        {"WSearch", kStartDisabled, false, false, false},
        {"XblAuthManager", kStartDisabled, false, false, false},
        {"WinDefend", kStartAuto, false, true, false},
        {"Spooler", kStartAuto, false, true, false},   // already back (a previous restore): nothing to do
    };
    const auto r = plan_restore(s, now);
    CHECK(r.size() == 3);
    auto get = [&](const char* n) -> const RestoreAction* { for (auto& a : r) if (a.name == n) return &a; return nullptr; };
    CHECK(get("SysMain") && get("SysMain")->set_start && get("SysMain")->start_type == kStartAuto && get("SysMain")->start);
    CHECK(get("WSearch") && get("WSearch")->delayed_auto && get("WSearch")->start);
    CHECK(get("XblAuthManager") && get("XblAuthManager")->set_start && !get("XblAuthManager")->start);   // was not running
    CHECK(!get("WinDefend") && !get("Gone") && !get("Spooler"));

    // Restore is idempotent: once applied, nothing is left to do.
    std::vector<ServiceInfo> done = {
        {"SysMain", kStartAuto, false, true, false}, {"WSearch", kStartAuto, true, true, false},
        {"XblAuthManager", kStartDemand, false, false, false}, {"Spooler", kStartAuto, false, true, false},
    };
    CHECK(plan_restore(s, done).empty());
}

static void test_config() {
    Config c;
    std::string err;
    CHECK(parse_config(R"({"version":1,"account":"Mac","wsm_root":"D:\\WSM","bin_dir":"D:\\WSM\\bin",
        "services":{"mode":"stop","defaults":false,"stop":["SysMain","Xbox*"],"keep":["Spooler"]},
        "memory_mib":24576,"cpus":8,"shutdown_timeout_s":5,"scale":"integer"})", c, err));
    CHECK(c.account == "Mac" && c.wsm_root == "D:\\WSM" && c.bin_dir == "D:\\WSM\\bin");
    CHECK(c.services.mode == "stop" && !c.services.use_defaults && c.services.stop.size() == 2 && c.services.keep.size() == 1);
    CHECK(c.memory_mib == 24576 && c.cpus == 8);
    CHECK(c.shutdown_timeout_s == 15);                       // clamped
    CHECK(c.scale == "integer");
    CHECK(c.presenter == "exclusive");
    CHECK(c.menu_hotkey == "Ctrl+Alt+Shift+M" && c.exit_hotkey == "Ctrl+Alt+Shift+Q");
    CHECK(parse_config("{}", c, err) && c.services.use_defaults && c.services.mode == "disable" && c.memory_mib == 0);
    CHECK(!parse_config(R"({"services":{"stop":["*"]}})", c, err));
    CHECK(!parse_config(R"({"services":{"keep":["a;b"]}})", c, err));
    CHECK(!parse_config(R"({"services":{"mode":"delete"}})", c, err));
    CHECK(!parse_config(R"({"memory_mib":-1})", c, err));
    CHECK(!parse_config(R"({"version":3})", c, err));
    CHECK(!parse_config(R"({"presenter":"dwm-off"})", c, err));
    CHECK(parse_config(R"({"presenter":"borderless"})", c, err) && c.presenter == "borderless");
    CHECK(!parse_config("not json", c, err));
}

static void test_start_size() {
    const prof::Size normal{4, 8192};
    const uint64_t host = 32768;                             // 32 GiB, 16 threads
    // Mac Mode with -RamGiB 24: above the normal host/2 limit, below host - 4 GiB. The normal size is saved.
    auto d = start_size(true, 24576, 0, nullptr, false, normal, host, 16);
    CHECK(d.set && d.size.memory_mib == 24576 && d.size.cpus == 4);
    CHECK(d.saved == SizeDecision::Saved::Write && d.save == normal);
    // Too much: clamped to host - 4 GiB.
    d = start_size(true, 40000, 64, nullptr, false, normal, host, 16);
    CHECK(d.size.memory_mib == 28672 && d.size.cpus == 15);
    // A second Mac Mode start (vm.toml already big, saved file present): nothing to write, the saved size is kept.
    const prof::Size big{4, 24576};
    d = start_size(true, 24576, 0, &normal, false, big, host, 16);
    CHECK(!d.set && d.saved == SizeDecision::Saved::Keep);
    // Back in the normal account: the saved size comes back once and the file goes.
    d = start_size(false, 24576, 0, &normal, false, big, host, 16);
    CHECK(d.set && d.size == normal && d.saved == SizeDecision::Saved::Remove);
    // ... unless resource profiles manage the size: they bring their own size back; the file just goes.
    d = start_size(false, 24576, 0, &normal, true, big, host, 16);
    CHECK(!d.set && d.saved == SizeDecision::Saved::Remove);
    // With profiles on, Mac Mode still wins for its own start but saves nothing.
    d = start_size(true, 24576, 0, nullptr, true, normal, host, 16);
    CHECK(d.set && d.saved == SizeDecision::Saved::Keep);
    // No RAM option: Mac Mode does not change the size; the normal account with nothing saved does nothing.
    d = start_size(true, 0, 0, nullptr, false, normal, host, 16);
    CHECK(!d.set && d.saved == SizeDecision::Saved::Keep);
    d = start_size(false, 0, 0, nullptr, false, normal, host, 16);
    CHECK(!d.set && d.saved == SizeDecision::Saved::Keep);
    // A small PC: never below the normal limit nor the 4 GiB floor.
    CHECK(limits(8192, 4).max_mib == 4096);
    d = start_size(true, 12288, 0, nullptr, false, prof::Size{2, 4096}, 8192, 4);
    CHECK(!d.set && d.size.memory_mib == 4096);
}

int main() {
    test_glob_and_patterns();
    test_protected_list();
    test_plan_trim();
    test_state_round_trip_and_merge();
    test_restore_plan();
    test_config();
    test_start_size();
    if (failures) { std::cerr << failures << " failure(s)\n"; return 1; }
    std::cout << "wsm_mac_mode_tests: all passed\n";
    return 0;
}
