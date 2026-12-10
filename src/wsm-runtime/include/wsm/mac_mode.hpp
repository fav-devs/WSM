#pragma once
// Mac Mode (docs/mac-mode.md): a Windows account whose shell is WSM's launcher, so that session runs QEMU and the Mac
// and nothing else. This header is the pure part (no Windows API), unit tested on Linux by wsm_mac_mode_tests:
//   - which services the session trims, which it never touches, and the state file that undoes it exactly;
//   - the configuration the installer writes (%ProgramData%\WSM\MacMode\config.json);
//   - the VM size a Mac Mode start uses, and how the normal size comes back afterwards.
// The Windows side is src/wsm-runtime/src/wsm_mac_mode.cpp (wsm-macmode.exe: the shell and the SYSTEM service helper)
// and scripts/Install-MacMode.ps1.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/resource_profiles.hpp"

namespace wsm::macmode {

// SERVICE_*_START values of the Service Control Manager.
constexpr uint32_t kStartBoot = 0, kStartSystem = 1, kStartAuto = 2, kStartDemand = 3, kStartDisabled = 4;

inline char lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

inline bool lower_eq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

// Case-insensitive glob: '*' any run, '?' one character. Service names are case-insensitive on Windows.
inline bool glob_match(const std::string& pat, const std::string& name) {
    size_t p = 0, n = 0, star = std::string::npos, mark = 0;
    while (n < name.size()) {
        if (p < pat.size() && (pat[p] == '?' || lower(pat[p]) == lower(name[n]))) { ++p; ++n; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = n; }
        else if (star != std::string::npos) { p = star + 1; n = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// A service name or pattern the installer and the helper accept: letters, digits, _ . - $ and the wildcards * ?.
// (Per-user services carry a suffix like OneSyncSvc_4a2b1; SQL instances a '$'.) A pattern of only wildcards is refused:
// "*" would mean every service.
inline bool valid_pattern(const std::string& s) {
    if (s.empty() || s.size() > 256) return false;
    bool literal = false;
    for (char c : s) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-' || c == '$') literal = true;
        else if (c != '*' && c != '?') return false;
    }
    return literal;
}

inline bool any_match(const std::vector<std::string>& pats, const std::string& name) {
    for (auto& p : pats) if (glob_match(p, name)) return true;
    return false;
}

// Never stopped or reconfigured, whatever the lists say: security, boot, networking, the scheduler that restores
// everything, the hypervisor QEMU runs on, audio the Mac plays through, the display driver's container, Windows Update.
inline const std::vector<std::string>& protected_patterns() {
    static const std::vector<std::string> v = {
        // Defender and security (Tamper Protection guards most of these anyway; Mac Mode never tries)
        "WinDefend", "Sense", "WdNisSvc", "WdNisDrv", "WdFilter", "WdBoot", "WdDevFlt", "MpKsl*", "MDCoreSvc", "SecurityHealthService", "wscsvc",
        "SgrmBroker", "webthreatdefsvc", "webthreatdefusersvc*", "mpssvc", "BFE", "EventLog", "KeyIso", "VaultSvc", "SamSs",
        "CryptSvc", "Netlogon", "LSM", "gpsvc", "TrustedInstaller", "AppIDSvc", "SENS",
        // core / boot
        "RpcSs", "RpcEptMapper", "DcomLaunch", "Power", "PlugPlay", "ProfSvc", "UserManager", "Winmgmt", "Schedule",
        "BrokerInfrastructure", "SystemEventsBroker", "CoreMessagingRegistrar", "StateRepository", "TimeBrokerSvc",
        "AppXSvc", "ClipSVC", "LicenseManager", "camsvc", "DeviceInstall", "DsmSvc", "TokenBroker", "seclogon",
        "Themes", "FontCache", "W32Time", "DispBrokerDesktopSvc", "DisplayEnhancementService",
        // networking (QEMU's user network and the bridge need the whole stack)
        "Dhcp", "Dnscache", "NlaSvc", "nsi", "netprofm", "Netman", "Wcmsvc", "WlanSvc", "iphlpsvc", "LanmanWorkstation",
        "WinHttpAutoProxySvc", "NcbService", "dot3svc", "BITS", "lmhosts", "mpsdrv", "IKEEXT", "PolicyAgent", "SharedAccess",
        // Windows Update orchestration: left alone on purpose
        "wuauserv", "UsoSvc", "WaaSMedicSvc", "DoSvc",
        // hypervisor (WHPX) and virtualization
        "HvHost", "vmcompute", "vmms", "hns", "nvagent", "vmic*", "WinHvPlatform*",
        // audio (the Mac's sound plays through Windows)
        "Audiosrv", "AudioEndpointBuilder", "MMCSS",
        // display: the NVIDIA/AMD/Intel display containers belong to the driver
        "NVDisplay.ContainerLocalSystem", "nvlddmkm", "AMD External Events Utility", "igfxCUIService*", "cplspcon",
        // WSM's own (USB redirection) and the scheduler-run helper itself
        "UsbDk", "WSM*",
    };
    return v;
}

// Trimmed by default (the -StopServices / -KeepServices switches add to / take from this). Optional services only:
// prefetch, indexing, printing, telemetry, Xbox, NVIDIA's GeForce Experience containers and telemetry.
inline const std::vector<std::string>& default_stop_patterns() {
    static const std::vector<std::string> v = {
        "SysMain", "WSearch", "Spooler", "PrintNotify", "DiagTrack", "dmwappushservice", "diagsvc", "DPS", "WdiServiceHost",
        "WdiSystemHost", "WerSvc", "PcaSvc", "MapsBroker", "RetailDemo", "Fax", "wisvc", "lfsvc", "TabletInputService",
        "XblAuthManager", "XblGameSave", "XboxGipSvc", "XboxNetApiSvc", "Xbox*", "GamingServices", "GamingServicesNet",
        "NvContainerLocalSystem", "NvContainerNetworkService", "NvTelemetryContainer", "FvSvc",
        "edgeupdate", "edgeupdatem", "MicrosoftEdgeElevationService",
    };
    return v;
}

inline bool is_protected(const std::string& name) { return any_match(protected_patterns(), name); }

struct ServiceInfo {
    std::string name;
    uint32_t start_type = kStartDemand;
    bool delayed_auto = false;
    bool running = false;
    bool is_driver = false;     // kernel / file-system driver: never touched
};

struct ServiceConfig {
    std::string mode = "disable";          // "disable": Disabled for the session (nothing restarts them), "stop": only stop
    bool use_defaults = true;
    std::vector<std::string> stop, keep;   // patterns added to / removed from the defaults
};

struct Decision {
    enum Kind { Trim, SkipProtected, SkipKept, SkipDriver, SkipBootSystem, SkipAlreadyOff };
    Kind kind = Trim;
    std::string name;
    uint32_t prev_start = kStartDemand;
    bool prev_delayed = false;
    bool was_running = false;
};

inline const char* kind_name(Decision::Kind k) {
    switch (k) {
    case Decision::Trim: return "trim";
    case Decision::SkipProtected: return "protected";
    case Decision::SkipKept: return "kept";
    case Decision::SkipDriver: return "driver";
    case Decision::SkipBootSystem: return "boot/system start";
    case Decision::SkipAlreadyOff: return "already off";
    }
    return "?";
}

// One decision per installed service that the stop list names (others are not mentioned). Sorted by name.
inline std::vector<Decision> plan_trim(const std::vector<ServiceInfo>& installed, const ServiceConfig& cfg) {
    std::vector<Decision> out;
    for (const auto& s : installed) {
        const bool named = (cfg.use_defaults && any_match(default_stop_patterns(), s.name)) || any_match(cfg.stop, s.name);
        if (!named) continue;
        Decision d;
        d.name = s.name; d.prev_start = s.start_type; d.prev_delayed = s.delayed_auto; d.was_running = s.running;
        if (is_protected(s.name)) d.kind = Decision::SkipProtected;           // protection wins over every list
        else if (s.is_driver) d.kind = Decision::SkipDriver;
        else if (s.start_type == kStartBoot || s.start_type == kStartSystem) d.kind = Decision::SkipBootSystem;
        else if (any_match(cfg.keep, s.name)) d.kind = Decision::SkipKept;
        else if (!s.running && (s.start_type == kStartDisabled || cfg.mode == "stop")) d.kind = Decision::SkipAlreadyOff;
        out.push_back(d);
    }
    std::sort(out.begin(), out.end(), [](const Decision& a, const Decision& b) { return a.name < b.name; });
    return out;
}

// ---- the state file (%ProgramData%\WSM\MacMode\services-state.json) -------------------------------------------
// What each trimmed service was before the session: restore puts exactly that back, and nothing else.
struct SavedService {
    std::string name;
    uint32_t start_type = kStartDemand;
    bool delayed_auto = false;
    bool was_running = false;
};
struct State {
    int version = 1;
    std::string mode = "disable";
    std::string started;                   // ISO time of the first trim (informational)
    std::vector<SavedService> services;
};

inline std::string state_json(const State& s) {
    using wsm::runtime::mj::quote;
    std::string j = "{\"version\":" + std::to_string(s.version) + ",\"mode\":" + quote(s.mode) + ",\"started\":" + quote(s.started) +
                    ",\"services\":[";
    for (size_t i = 0; i < s.services.size(); ++i) {
        const auto& v = s.services[i];
        j += (i ? ",\n  " : "\n  ");
        j += "{\"name\":" + quote(v.name) + ",\"start_type\":" + std::to_string(v.start_type) + ",\"delayed_auto\":" +
             (v.delayed_auto ? "true" : "false") + ",\"was_running\":" + (v.was_running ? "true" : "false") + "}";
    }
    return j + "\n]}\n";
}

// Strict: a state file that does not parse is reported, never half-applied.
inline bool parse_state(const std::string& text, State& out, std::string& err) {
    namespace mj = wsm::runtime::mj;
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) { err = "not a JSON object"; return false; }
    State s;
    s.version = static_cast<int>(v.num("version", 0));
    if (s.version != 1) { err = "unknown state version"; return false; }
    s.mode = v.str("mode", "disable");
    s.started = v.str("started");
    const mj::Value* a = v.get("services");
    if (!a || !a->is_arr()) { err = "no services list"; return false; }
    for (const auto& e : a->a) {
        SavedService x;
        x.name = e.str("name");
        const double st = e.num("start_type", -1);
        if (!valid_pattern(x.name) || x.name.find_first_of("*?") != std::string::npos || st < 0 || st > 4) {
            err = "bad service entry"; return false;
        }
        x.start_type = static_cast<uint32_t>(st);
        x.delayed_auto = e.boolean("delayed_auto", false);
        x.was_running = e.boolean("was_running", false);
        s.services.push_back(x);
    }
    out = s;
    return true;
}

// The state after a trim. A service already in `prev` keeps its recorded original (a second trim in the same session,
// or one after a crash, must not record the trimmed state as the original). New trims are added.
inline State merge_trim(const State* prev, const std::vector<Decision>& plan, const std::string& mode, const std::string& now) {
    State s;
    if (prev) s = *prev;
    else { s.mode = mode; s.started = now; }
    for (const auto& d : plan) {
        if (d.kind != Decision::Trim) continue;
        const bool known = std::any_of(s.services.begin(), s.services.end(), [&](const SavedService& x) {
            return lower_eq(x.name, d.name);
        });
        if (!known) s.services.push_back({d.name, d.prev_start, d.prev_delayed, d.was_running});
    }
    return s;
}

struct RestoreAction {
    std::string name;
    bool set_start = false;
    uint32_t start_type = kStartDemand;
    bool delayed_auto = false;
    bool start = false;                    // it ran before the session and does not run now
};

// What to do to put the recorded states back. Services that vanished meanwhile are skipped; a protected name in the
// file (it is admin-only, but still) is never acted on.
inline std::vector<RestoreAction> plan_restore(const State& st, const std::vector<ServiceInfo>& current) {
    std::vector<RestoreAction> out;
    for (const auto& saved : st.services) {
        if (is_protected(saved.name)) continue;
        auto it = std::find_if(current.begin(), current.end(), [&](const ServiceInfo& c) { return lower_eq(c.name, saved.name); });
        if (it == current.end() || it->is_driver) continue;
        RestoreAction a;
        a.name = it->name;
        a.start_type = saved.start_type;
        a.delayed_auto = saved.delayed_auto;
        a.set_start = it->start_type != saved.start_type || (saved.start_type == kStartAuto && it->delayed_auto != saved.delayed_auto);
        a.start = saved.was_running && !it->running && saved.start_type != kStartDisabled;
        if (a.set_start || a.start) out.push_back(a);
    }
    return out;
}

// ---- configuration (%ProgramData%\WSM\MacMode\config.json, written by Install-MacMode.ps1) ----------------------
struct Config {
    int version = 1;
    std::string account = "Mac";
    std::string wsm_root;                  // the WSM root the Mac account uses (WSM_ROOT for its wsmd)
    std::string bin_dir;                   // where wsmd.exe / wsm.exe are
    ServiceConfig services;
    int memory_mib = 0;                    // 0 = the VM's normal size
    int cpus = 0;
    int shutdown_timeout_s = 180;          // clean macOS shutdown before signing out
    std::string scale = "fit";             // Mac display scale (docs/desktop-mode.md)
    // "exclusive": ask the desktop window for the exclusive-fullscreen / independent-flip presenter (docs/mac-mode.md,
    // section B; `wsm desktop --exclusive`); "borderless": the ordinary borderless full-screen window.
    std::string presenter = "exclusive";
    std::string menu_hotkey = "Ctrl+Alt+Shift+M";
    std::string exit_hotkey = "Ctrl+Alt+Shift+Q";
};

inline std::vector<std::string> string_list(const wsm::runtime::mj::Value* v) {
    std::vector<std::string> out;
    if (v && v->is_arr()) for (auto& e : v->a) if (e.is_str()) out.push_back(e.s);
    return out;
}

inline bool parse_config(const std::string& text, Config& out, std::string& err) {
    namespace mj = wsm::runtime::mj;
    mj::Value v;
    if (!mj::parse(text, v) || !v.is_obj()) { err = "not a JSON object"; return false; }
    Config c;
    c.version = static_cast<int>(v.num("version", 1));
    if (c.version != 1) { err = "unknown config version"; return false; }
    c.account = v.str("account", c.account);
    c.wsm_root = v.str("wsm_root");
    c.bin_dir = v.str("bin_dir");
    if (const mj::Value* s = v.get("services"); s && s->is_obj()) {
        c.services.mode = s->str("mode", "disable");
        c.services.use_defaults = s->boolean("defaults", true);
        c.services.stop = string_list(s->get("stop"));
        c.services.keep = string_list(s->get("keep"));
    }
    if (c.services.mode != "disable" && c.services.mode != "stop") { err = "services.mode must be disable or stop"; return false; }
    for (auto* l : {&c.services.stop, &c.services.keep})
        for (auto& p : *l) if (!valid_pattern(p)) { err = "bad service name or pattern: " + p; return false; }
    c.memory_mib = static_cast<int>(v.num("memory_mib", 0));
    c.cpus = static_cast<int>(v.num("cpus", 0));
    if (c.memory_mib < 0 || c.memory_mib > (1 << 22) || c.cpus < 0 || c.cpus > 1024) { err = "bad memory_mib or cpus"; return false; }
    c.shutdown_timeout_s = std::clamp(static_cast<int>(v.num("shutdown_timeout_s", 180)), 15, 1800);
    c.scale = v.str("scale", "fit");
    if (c.scale != "fit" && c.scale != "fill" && c.scale != "integer" && c.scale != "native") c.scale = "fit";
    c.presenter = v.str("presenter", "exclusive");
    if (c.presenter != "exclusive" && c.presenter != "borderless") { err = "presenter must be exclusive or borderless"; return false; }
    c.menu_hotkey = v.str("menu_hotkey", c.menu_hotkey);
    c.exit_hotkey = v.str("exit_hotkey", c.exit_hotkey);
    out = c;
    return true;
}

// ---- VM size in Mac Mode (docs/mac-mode.md#memory) ------------------------------------------------------------
// With Windows reduced to QEMU and the Mac, the VM may have more than the normal "host RAM / 2": all but 4 GiB
// (Windows, DWM and QEMU's own overhead), never less than the normal limit.
inline wsm::runtime::profiles::Limits limits(uint64_t host_ram_mib, int host_cores) {
    auto l = wsm::runtime::profiles::host_limits(host_ram_mib, host_cores);
    const uint64_t big = host_ram_mib > 4096 ? (host_ram_mib - 4096) / 256 * 256 : 0;
    l.max_mib = std::max<int>(l.max_mib, static_cast<int>(std::min<uint64_t>(big, 1u << 22)));
    return l;
}

struct SizeDecision {
    bool set = false;                      // write `size` to vm.toml before this cold start
    wsm::runtime::profiles::Size size{};
    enum class Saved { Keep, Write, Remove } saved = Saved::Keep;   // runtime\config\mac-mode-restore.json
    wsm::runtime::profiles::Size save{};
};

// mac_mode: this wsmd runs in the Mac Mode session (the launcher sets WSM_MAC_MODE=1).
// saved: the normal size recorded at the first Mac Mode start (mac-mode-restore.json), or null.
// profiles_enabled: resource profiles manage the size, so they bring the normal size back themselves.
inline SizeDecision start_size(bool mac_mode, int want_mib, int want_cpus, const wsm::runtime::profiles::Size* saved,
                               bool profiles_enabled, wsm::runtime::profiles::Size current, uint64_t host_ram_mib, int host_cores) {
    SizeDecision d;
    if (mac_mode && (want_mib > 0 || want_cpus > 0)) {
        auto s = current;
        if (want_mib > 0) s.memory_mib = want_mib;
        if (want_cpus > 0) s.cpus = want_cpus;
        s = wsm::runtime::profiles::clamp(s, limits(host_ram_mib, host_cores));
        d.size = s;
        d.set = s != current;
        if (d.set && !saved && !profiles_enabled) { d.saved = SizeDecision::Saved::Write; d.save = current; }
        return d;
    }
    if (!mac_mode && saved) {
        d.saved = SizeDecision::Saved::Remove;
        if (!profiles_enabled && *saved != current) { d.set = true; d.size = *saved; }
    }
    return d;
}

} // namespace wsm::macmode
