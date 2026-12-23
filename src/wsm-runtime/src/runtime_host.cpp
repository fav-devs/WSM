#include "wsm/gpu_select.hpp"
#include "wsm/child_processes.hpp"
#include "wsm/event_log.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/canvas_state.hpp"
#include "wsm/second_display_api.hpp"
#include "wsm/guest_display_api.hpp"
#include <sstream>
#include "wsm/qmp_unix.hpp"
#include "wsm/qemu_extra_args.hpp"
#include "wsm/extra_args_merge.hpp"
#include "wsm/qmp_locate.hpp"
#include "wsm/devices/device_settings.hpp"
#include "wsm/audio_input.hpp"
#include "wsm/net_config.hpp"
#include "wsm/process_identity.hpp"
#include "wsm/vm_health.hpp"
#include "wsm/ssh_port.hpp"
#include "wsm/restore_manager.hpp"
#include "wsm/bus/bus_connect.hpp"
#include "wsm/bus/meminfo.hpp"
#include "wsm/graphics_fallback.hpp"
#include "wsm/macos27.hpp"
#include "wsm/opencore_switch.hpp"

#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>

namespace fs = std::filesystem;

namespace wsm::runtime {

const char* rt_state_name(RtState s) {
    switch (s) {
        case RtState::NotInstalled: return "not_installed";
        case RtState::Off: return "stopped";
        case RtState::Starting: return "starting";
        case RtState::Running: return "ready";
        case RtState::Paused: return "paused";
        case RtState::Stopping: return "stopping";
    }
    return "unknown";
}

std::string locate_qmp_socket(const std::string& vm_dir, std::string* from) {
    struct Cached { std::string path, from; ULONGLONG at = 0; };
    static std::mutex m;
    static std::map<std::string, Cached> cache;
    {
        std::lock_guard<std::mutex> lk(m);
        auto it = cache.find(vm_dir);
        if (it != cache.end() && GetTickCount64() - it->second.at < 3000) {
            if (from) *from = it->second.from;
            return it->second.path;
        }
    }
    std::string toml;
    {
        std::ifstream f(vm_dir + "\\vm.toml", std::ios::binary);
        toml.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    // AF_UNIX sockets are files (reparse points) on Windows: their attributes are readable while they exist
    auto exists = [](const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
    std::vector<qmploc::TempSocket> temp;
    char tmp[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathA(MAX_PATH, tmp);
    if (n && n < MAX_PATH) {
        WIN32_FIND_DATAA fd{};
        const std::string dir = std::string(tmp) + "reims-ctl\\";
        HANDLE h = FindFirstFileA((dir + "*.qmp").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                temp.push_back({dir + fd.cFileName, (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime});
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    }
    const auto c = qmploc::choose(vm_dir, toml, exists, temp);
    std::lock_guard<std::mutex> lk(m);
    cache[vm_dir] = {c.path, c.from, GetTickCount64()};
    if (from) *from = c.from;
    return c.path;
}

std::string RuntimeHost::qmp_socket() const { return locate_qmp_socket(vm_dir_); }

RuntimeHost::RuntimeHost(std::string root, std::string vm) : root_(std::move(root)), vm_(std::move(vm)) {
    vm_dir_ = root_ + "\\runtime\\reims-ctl\\vms\\" + vm_;
    reims_ctl_ = root_ + "\\cache\\cargo\\bin\\reims-ctl.exe";
}

int RuntimeHost::reims(const std::string& args, std::string* out) const {
    SetEnvironmentVariableA("XDG_DATA_HOME", (root_ + "\\runtime").c_str());
    // A start of a macOS 27 runtime makes the GPU device with one display (macos27.hpp).
    SetEnvironmentVariableA(kOneDisplayEnv, is_macos27() ? "1" : nullptr);
    SetEnvironmentVariableA("XDG_CACHE_HOME", (root_ + "\\cache").c_str());
    if (args.rfind("start ", 0) == 0) wsm::core::keep_previous_run_logs(root_, vm_dir_);
    std::string cmd = "\"" + reims_ctl_ + "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    CreatePipe(&rd, &wr, &sa, 0);
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    si.hStdOutput = wr; si.hStdError = wr; si.hStdInput = nul;   // never wait on an input nobody gives
    PROCESS_INFORMATION pi{};
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    // Only the three standard handles are inherited: reims-ctl starts QEMU, and QEMU must not end up holding
    // any other handle of wsmd (a listen socket of the WebDAV share, for one).
    BOOL started = wsm::runtime::create_owned_process_with_handles_a(nullptr, buf.data(), CREATE_NO_WINDOW, nullptr, root_.c_str(), &si, &pi,
                                                                     {wr, nul, wr});
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
        CloseHandle(rd); CloseHandle(wr); return -1;
    }
    CloseHandle(wr);
    std::string acc; char chunk[2048]; DWORD n = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &n, nullptr) && n) acc.append(chunk, n);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    wsm::core::LogTo(root_, "runtime.log") << "reims-ctl " << args << " -> " << code << "\n" << acc << "\n";
    if (code != 0) wsm::core::log_command_failure(root_, "runtime", args, static_cast<int>(code), acc);
    if (out) *out = acc;
    return static_cast<int>(code);
}

uint32_t RuntimeHost::pid() const {
    std::ifstream f(vm_dir_ + "\\qemu.pid");
    uint32_t p = 0;
    if (!(f >> p) || !p) return 0;
    return process_runs_executable(p, root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe") ? p : 0;
}

// The other VMs under vms\ whose QEMU runs (clones started for a test): their directories and QEMU pids.
static std::vector<std::pair<fs::path, uint32_t>> other_running_vms(const std::string& root, const std::string& vm) {
    std::vector<std::pair<fs::path, uint32_t>> out;
    const std::string exe = root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe";
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root + "\\runtime\\reims-ctl\\vms", ec)) {
        if (e.path().filename().string() == vm) continue;
        std::ifstream f(e.path() / "qemu.pid");
        uint32_t p = 0;
        if ((f >> p) && p && process_runs_executable(p, exe)) out.emplace_back(e.path(), p);
    }
    return out;
}

uint32_t RuntimeHost::memory_qemu_pid() const {
    const uint32_t own = pid();
    std::vector<uint32_t> others;
    if (!own)
        for (const auto& [dir, p] : other_running_vms(root_, vm_)) others.push_back(p);
    return bus::mem::choose_qemu_pid(own, others);
}

std::string RuntimeHost::bus_device_name() const {
    fs::path dir = vm_dir_;
    if (!pid()) {
        const auto others = other_running_vms(root_, vm_);
        if (others.size() == 1) dir = others[0].first;
    }
    std::ifstream f(dir / "vm.toml", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return bus::connect::device_name(text);
}

bool RuntimeHost::qmp(const std::string& json, std::string& resp, uint32_t timeout_ms) const {
    return wsm::core::QmpUnixClient(qmp_socket()).execute(json, resp, timeout_ms);
}

RtStatus RuntimeHost::status() const {
    RtStatus s;
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { s.state = RtState::NotInstalled; return s; }
    s.pid = pid();
    if (!s.pid) { s.state = RtState::Off; return s; }
    std::string r;
    s.qmp_socket = locate_qmp_socket(vm_dir_, &s.qmp_from);
    s.qmp_reachable = qmp("{\"execute\":\"query-status\"}", r, 1500);
    if (!s.qmp_reachable) {
        // QEMU has run for 2 minutes and its QMP still does not answer: not "starting" any more (that state once never
        // ended, and kept everything that waits for "running" off). Running, without QMP; the status says so.
        s.state = RtState::Starting;
        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, s.pid)) {
            FILETIME created{}, exited{}, kernel{}, user{}, now{};
            if (GetProcessTimes(h, &created, &exited, &kernel, &user)) {
                GetSystemTimeAsFileTime(&now);
                const auto ft = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
                if (ft(now) > ft(created) && (ft(now) - ft(created)) / 10000 > 120000) s.state = RtState::Running;
            }
            CloseHandle(h);
        }
    }
    else if (r.find("\"running\": true") != std::string::npos || r.find("\"running\":true") != std::string::npos) s.state = RtState::Running;
    else if (r.find("\"paused\"") != std::string::npos) s.state = RtState::Paused;
    else if (r.find("shutdown") != std::string::npos) s.state = RtState::Stopping;
    else s.state = RtState::Starting;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, s.pid);
    if (h) {
        PROCESS_MEMORY_COUNTERS_EX pmc{}; pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            s.working_set_mb = pmc.WorkingSetSize >> 20;
            s.private_mb = pmc.PrivateUsage >> 20;
        }
        CloseHandle(h);
    }
    return s;
}

bool RuntimeHost::pause(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"stop\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::resume(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    std::string r;
    if (!qmp("{\"execute\":\"cont\"}", r)) { err = "The runtime isn't running."; return false; }
    return true;
}

bool RuntimeHost::ensure_running(std::string& err, uint64_t* took_ms) {
    auto t0 = std::chrono::steady_clock::now();
    auto done = [&] {
        if (took_ms) *took_ms = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        return true;
    };
    auto st = status();
    if (st.state == RtState::NotInstalled) { err = "The macOS runtime isn't installed."; return false; }
    // Setup drives the runtime itself (stops, boots Recovery, restarts): never start it alongside
    // (two QEMUs on one disk) or change its options meanwhile.
    if (std::filesystem::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (st.state == RtState::Running || st.state == RtState::Starting) return done();
    if (st.state == RtState::Paused) {
        if (!resume(err)) return false;
        Sleep(250);
        if (status().state != RtState::Paused) return done();
        const std::string tail = qemu_log_tail(8192);
        if (tail.find("WHPX: Unexpected VP exit code 4") == std::string::npos) {
            err = "The macOS runtime remains paused. Save a diagnostic report in Settings.";
            return false;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (reims("stop " + vm_ + " --force") != 0 || reims("start " + vm_) != 0) {
            err = "The stopped macOS runtime couldn't be restarted."; return false;
        }
        return done();
    }
    std::lock_guard<std::mutex> l(mu_);
    // Another start (WSM's own at launch, an app being opened) finished while this one waited for the lock.
    if (pid()) return done();
    // A PID may now belong to another program. Preserve its file for diagnostics, and
    // never let a stale PID prevent startup or cause an unrelated process to be stopped.
    if (!pid() && fs::exists(vm_dir_ + "\\qemu.pid")) {
        std::string reply;
        if (qmp("{\"execute\":\"query-status\"}", reply, 500)) {
            err = "The runtime process identity couldn't be verified. Save a diagnostic report."; return false;
        }
        std::error_code ec;
        fs::rename(vm_dir_ + "\\qemu.pid", vm_dir_ + "\\qemu.pid.stale-" + std::to_string(GetTickCount64()), ec);
        if (ec) { err = "WSM couldn't preserve the stale runtime process record."; return false; }
    }
    if (start_size_provider_) {                    // resource profiles: this cold start's CPU and memory
        int want_cpus = 0; uint64_t want_mib = 0;
        if (start_size_provider_(want_cpus, want_mib)) {
            int cur_cpus = 0; uint64_t cur_mib = 0;
            resources(cur_cpus, cur_mib);
            std::string set_err;
            if ((want_cpus != cur_cpus || want_mib != cur_mib) && !set_resources_locked(want_cpus, want_mib, set_err))
                wsm::core::LogTo(root_, "runtime.log") << "resource profile not applied: " << set_err << "\n";
        }
    }
    // A restore point / clone / Mac switch is changing the disk (docs/snapshots.md): never start over it.
    if (fs::exists(root_ + "\\runtime\\config\\restore-journal.json")) {
        err = "WSM is finishing a restore point operation; try again in a moment."; return false;
    }
    apply_profile();
    ensure_free_ssh_port();
    std::string out;
    if (reims("start " + vm_, &out) != 0) {
        // A GPU below reims-vgpu's floor makes QEMU exit at once (Intel Iris Xe, #193): start
        // on VMware SVGA instead, which every PC can draw (graphics_fallback.hpp).
        const auto fault = gpu_fault_in_log(out + qemu_log_tail(64 * 1024));
        bool fell_back = false;
        if (fault == GpuFault::BelowFloor && graphics() == "reims-vgpu" &&
            gpu_action(fault, 0, is_macos27()) == GpuAction::UseCompatible &&
            reims("set " + vm_ + " --graphics vmware-svga") == 0) {
            record_graphics_fallback(gpu_fault_name(fault));
            fell_back = reims("start " + vm_, &out) == 0;
        }
        if (!fell_back) {
            err = fault == GpuFault::BelowFloor && is_macos27()
                      ? "This PC's graphics can't run macOS 27, which needs GPU acceleration (the GPU lacks Vulkan features WSM's runtime needs)."
                      : "The macOS runtime didn't start.";
            return false;
        }
    }
    if (started_cb_) { int c = 0; uint64_t m = 0; resources(c, m); started_cb_(c, m); }
    if (after_start_) after_start_();
    return done();
}

void RuntimeHost::resources(int& cpus, uint64_t& memory_mib) const {
    cpus = 4; memory_mib = 5120;
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    for (std::string line; std::getline(toml, line);) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        const long long v = std::atoll(line.c_str() + eq + 1);
        if (key == "cpus" && v > 0 && v <= 64) cpus = static_cast<int>(v);
        if (key == "memory_mib" && v >= 1024) memory_mib = static_cast<uint64_t>(v);
    }
}

bool RuntimeHost::set_resources(int cpus, uint64_t memory_mib, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    return set_resources_locked(cpus, memory_mib, err);
}

bool RuntimeHost::set_resources_locked(int cpus, uint64_t memory_mib, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (reims("set " + vm_ + " --cpus " + std::to_string(cpus) + " --memory " + std::to_string(memory_mib) + "M") != 0) {
        err = "WSM couldn't save the runtime's resources."; return false;
    }
    return true;
}

std::string RuntimeHost::gpu_select() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    std::string line;
    while (std::getline(toml, line)) {
        if (line.rfind("MESA_VK_DEVICE_SELECT", 0) != 0) continue;
        const auto q1 = line.find('"'), q2 = line.rfind('"');
        if (q1 != std::string::npos && q2 > q1) return line.substr(q1 + 1, q2 - q1 - 1);
    }
    return "";
}

bool RuntimeHost::set_gpu_select(const std::string& setting, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    bool ok = false;
    const auto v = wsm::runtime::gpu::env_value_for(setting, ok);
    if (!ok) { err = "Use Auto or a vendor:device id such as 10de:2503."; return false; }
    if (reims("set " + vm_ + " --env MESA_VK_DEVICE_SELECT=" + (v ? *v : std::string())) != 0) {
        err = "WSM couldn't save the graphics adapter."; return false;
    }
    return true;
}

std::string RuntimeHost::display_resolution() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml");
    bool in_display = false;
    for (std::string line; std::getline(toml, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') { in_display = line == "[display]"; continue; }
        const auto eq = line.find('=');
        if (!in_display || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(0, key.find_first_not_of(" \t"));
        key.erase(key.find_last_not_of(" \t") + 1);
        if (key != "resolution") continue;
        const auto a = line.find('"', eq), b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return "1920x1080";
}

bool RuntimeHost::set_display_resolution(const std::string& resolution, std::string& err) {
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    std::lock_guard<std::mutex> l(mu_);
    if (reims("set " + vm_ + " --resolution " + resolution + " --env REIMS_VGPU_HEADLESS_MODE=" + resolution) != 0) { err = "WSM couldn't save the Mac screen size."; return false; }
    return true;
}

void RuntimeHost::ensure_free_ssh_port() {
    // Only while the runtime is off: QEMU itself holds the port while it runs.
    if (pid()) return;
    const int current = runtime_ssh_port(root_, vm_);
    if (tcp_port_free(current)) return;
    const int next = pick_free_ssh_port(current);
    if (next <= 0 || next == current) return;
    if (reims("set " + vm_ + " --ssh-port " + std::to_string(next)) == 0)
        wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Info, "runtime")
            << "SSH port " << current << " is used by another program; the runtime now uses " << next << "\n";
}

void RuntimeHost::apply_profile() {
    // v1: frames pushed by QEMU's VNC server (key -> pixel ~46 ms instead of ~580 ms with
    // screendumps), and zero writes stored as nothing (so the image can shrink). Before this was
    // set here it existed only on the machine it was measured on.
    // v2: the installed system disk on virtio-blk instead of emulated SATA (AHCI is slow under
    // WHPX; boot 60 s -> 47 s). Tried once: "2-trial" until macOS is seen up on it
    // (confirm_disk_profile), "2-ahci" when it wasn't and SATA was put back.
    const std::string mark = vm_dir_ + "\\wsm-profile";
    std::string all;
    {
        std::ifstream toml(vm_dir_ + "\\vm.toml");   // closed before reims-ctl rewrites it
        all.assign(std::istreambuf_iterator<char>(toml), std::istreambuf_iterator<char>());
    }
    // Always, once installed: no window for macOS's screen (setup leaves it on; it showed the
    // Apple logo and progress bar at every boot).
    if (std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        all.find("REIMS_VGPU_WINDOW = \"0\"") == std::string::npos)
        reims("set " + vm_ + " --env REIMS_VGPU_WINDOW=0");
    // WSM's QEMU options, checked against vm.toml itself (setup replaces the extra args, so a
    // marker file could claim options that are gone): frames pushed by QEMU's VNC server, zero
    // writes stored as nothing (so the image can shrink), and two QMP sockets of WSM's own,
    // held open for input and frame capture (QEMU serves one client per QMP socket).
    std::string d = vm_dir_;
    for (auto& c : d) if (c == '\\') c = '/';
    // The LAN card (Settings > Network > Bridged) rides on the same extra-args string, so the two
    // checks below keep it in step with the setting: NAT leaves no trace of it in vm.toml.
    const std::string lan = net_args_ ? net_args_() : std::string();
    const std::string mic = audio_args_ ? audio_args_() : std::string();
    // WSM bus / UVC camera: only devices this QEMU has (DeviceHost checks), so a stock QEMU still starts.
    const std::string dev = devices_args_ ? devices_args_() : std::string();
    // Canvas display (window mode, off by default; docs/canvas-display.md) reads head 1 through the same VNC server.
    canvas::Settings canvas_set;
    { std::ifstream f(root_ + "/runtime/config/canvas-display.json", std::ios::binary); std::stringstream ss; ss << f.rdbuf(); canvas::from_json(ss.str(), canvas::Settings{}, canvas_set); }
    // macOS 27: the device has one display (macos27.hpp), so no head-1 VNC server (QEMU wouldn't start with it).
    const bool one_head = is_macos27();
    if (one_head) canvas_set.mode = canvas::Mode::Off;
    const std::string canvas_args = canvas::extra_args(canvas_set);
    // The Mac's screen size (Settings > Mac display; docs/window-mode-resize.md): by default the largest Windows
    // monitor's, so window mode is 1:1 there instead of a 1920x1080 picture scaled up. Applied at a VM start.
    const gd::Choice disp = gd::resolve(gd::load(root_, all), gd::windows_monitors());
    // Real extra Mac displays for Desktop mode (off by default; docs/multi-display.md): VNC servers for heads 2 and 3, and one
    // resolution value for all four heads. Off: nothing here changes (the single value, no extra servers).
    const sd::Settings multi = one_head ? sd::Settings{} : sd::load_settings(root_);
    const std::string multi_args = sd::extra_args(multi);
    std::string disp_args = gd::extra_args(disp);
    std::string want_res = disp.width > 0 ? std::to_string(disp.width) + "x" + std::to_string(disp.height) : std::string();
    if (multi.enabled()) {
        const auto mons = gd::windows_monitors();
        const sd::Size head0{disp.width > 0 ? disp.width : gd::kDeviceW, disp.height > 0 ? disp.height : gd::kDeviceH};
        const sd::Plan plan = sd::plan_for(multi, mons, -1, head0);
        sd::Size sz[sd::kMaxExtra];
        for (int i = 0; i < sd::kMaxExtra; ++i)
            sz[i] = i < static_cast<int>(plan.sizes.size()) ? plan.sizes[static_cast<size_t>(i)] : sd::size_for(multi, i, -1, mons, head0);
        want_res = sd::resolution_value(disp, sz, std::clamp(multi.count, 1, sd::kMaxExtra));
        disp_args = sd::resolution_arg(want_res);
        wsm::core::LogTo(root_, "runtime.log") << "Extra Mac displays: " << multi.count << " (heads 2.." << (1 + multi.count) << "), resolution " << want_res << '\n';
    }
    const bool res_changed = sd::current_resolution(all) != want_res;
    // The macOS 27 build's work disk (macos27.hpp): attached while wsm27-work.qcow2 exists.
    const bool work = has_work_disk();
    if (res_changed)
        wsm::core::LogTo(root_, "runtime.log") << "Mac display: " << (disp.width ? std::to_string(disp.width) + "x" + std::to_string(disp.height) : std::string("device default")) << " (" << disp.why << ")\n";
    if (all.find("unix:" + d + "/wsm-cap.sock") == std::string::npos || !qmploc::has_own_qmp(all, vm_dir_) || canvas::args_present(all) != !canvas_args.empty() || sd::args_need_update(all, multi) || res_changed ||
        all.find("l2-cache-size=32M") == std::string::npos ||
        work != (all.find("id=wsmwork") != std::string::npos) ||
        net::has_lan_card(all) != !lan.empty() ||
        audio::has_mic_card(all) != !mic.empty() ||
        !wsm::devices::args_match(all, dev)) {
        // WSM's own arguments; everything else already in vm.toml (a hand-added or installer-added
        // `-device wsm-fs-pci,...`, extra -qmp sockets, ...) is kept: reims-ctl's --extra-args replaces the whole list.
        const std::string wsm_args = "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-in.sock,server=on,wait=off") +
              " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(d) + "/wsm-cap.sock,server=on,wait=off") +
              " " + qmploc::own_qmp_arg(vm_dir_) +   // WSM's own QMP: never depends on where reims-ctl puts its socket
              (lan.empty() ? "" : " " + lan) + (canvas_args.empty() ? "" : " " + canvas_args) + (multi_args.empty() ? "" : " " + multi_args) + (disp_args.empty() ? "" : " " + disp_args) + (mic.empty() ? "" : " " + mic) + (dev.empty() ? "" : " " + dev) +
              (work ? " " + work_disk_extra_args(vm_dir_ + "\\" + kWorkDisk) : "");
        const auto existing = xargs::parse_toml_extra_args(all);
        std::vector<std::string> unsafe;
        const std::string merged = xargs::merge(wsm_args, existing, &unsafe);
        for (const auto& u : unsafe)
            wsm::core::LogTo(root_, "runtime.log") << "vm.toml: could not keep the argument (it has a quote or line break): " << u << "\n";
        if (xargs::merged_tokens(wsm_args, existing) != existing) {
            const std::string bak = vm_dir_ + "\\vm.toml.pre-extra-args";
            std::error_code bec;
            if (!std::filesystem::exists(bak)) std::filesystem::copy_file(vm_dir_ + "\\vm.toml", bak, bec);
            wsm::core::LogTo(root_, "runtime.log") << "vm.toml extra args updated (WSM's part only; " << xargs::preserved_args(existing).size() << " other argument(s) kept)\n";
            reims("set " + vm_ + " --extra-args \"" + merged + "\"");
        }
    }
    // The QEMU log, kept small (warnings only): without it WSM can't see the GPU being lost.
    if (!toml_logs_enabled(all)) reims("set " + vm_ + " --logs true --log-level warn");
    std::string v = profile_state();
    if (v.empty() || v == "0") {
        v = "1";
        std::ofstream(mark, std::ios::trunc) << v << "\n";
    }
    // Only once macOS is installed (setup ejects the installer first, as reims-ctl requires).
    if (v == "1" && std::filesystem::exists(root_ + "\\runtime\\config\\runtime-ready.json") &&
        reims("set " + vm_ + " --disk-controller virtio") == 0)
        std::ofstream(mark, std::ios::trunc) << "2-trial\n";
}

std::string RuntimeHost::profile_state() const {
    std::ifstream in(vm_dir_ + "\\wsm-profile");
    std::string v;
    std::getline(in, v);
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

void RuntimeHost::confirm_disk_profile(bool came_up) {
    if (profile_state() != "2-trial") return;
    const std::string mark = vm_dir_ + "\\wsm-profile";
    if (came_up) { std::ofstream(mark, std::ios::trunc) << "2\n"; return; }
    // macOS didn't come up on virtio: back to SATA for good, and start again.
    std::string e;
    {
        std::lock_guard<std::mutex> l(mu_);
        reims("stop " + vm_ + " --force");
        reims("set " + vm_ + " --disk-controller ahci");
        std::ofstream(mark, std::ios::trunc) << "2-ahci\n";
    }
    ensure_running(e);
}

bool RuntimeHost::has_work_disk() const {
    return std::filesystem::exists(vm_dir_ + "\\" + kWorkDisk);
}

bool RuntimeHost::set_work_disk(bool attach, std::string& err) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    const std::string disk = vm_dir_ + "\\" + kWorkDisk;
    std::error_code ec;
    if (attach && !fs::exists(disk)) {
        // Sparse: it only takes the space macOS writes to it (about 50 GB at the peak).
        const std::string bin = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
        std::string cl = "\"" + bin + "\" create -f qcow2 -o cluster_size=2M \"" + disk + "\" " + std::to_string(kWorkDiskGiB) + "G";
        STARTUPINFOA si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD rc = 1;
        if (wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                                  nullptr, nullptr, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 120000);
            GetExitCodeProcess(pi.hProcess, &rc);
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
        if (rc != 0 || !fs::exists(disk)) { fs::remove(disk, ec); err = "WSM couldn't create the work disk."; return false; }
    }
    if (!attach) fs::remove(disk, ec);
    if (!attach && fs::exists(disk)) { err = "WSM couldn't delete the work disk."; return false; }
    // vm.toml follows at the next cold start: apply_profile() adds or drops the disk's arguments
    // (WSM's own, extra_args_merge.hpp) together with the rest of WSM's QEMU options.
    return true;
}

bool RuntimeHost::compact(std::string& err, uint64_t* before_bytes, uint64_t* after_bytes) {
    namespace fs = std::filesystem;
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "The runtime must be stopped first."; return false; }
    // Rewriting the image drops its internal snapshots: never silently throw restore points away.
    if (SnapshotManager(root_).image_has_points()) { err = "Delete the restore points first: freeing up space rewrites the disk and would discard them."; return false; }
    const std::string bin = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-img.exe";
    const std::string disk = vm_dir_ + "\\disk.qcow2", tmp = vm_dir_ + "\\disk.compact.qcow2", old = vm_dir_ + "\\disk.old.qcow2";
    std::error_code ec;
    // Follow a link: the runtime's folder may live on another drive.
    uint64_t before = fs::file_size(disk, ec);
    if (ec) { err = "The runtime's disk wasn't found."; return false; }
    // Enough room for the new file next to the old one (it ends up far smaller than this).
    auto space = fs::space(vm_dir_, ec);
    if (!ec && space.available < before / 2) { err = "Not enough free space to compact the runtime."; return false; }
    fs::remove(tmp, ec);
    auto run = [](const std::string& cmdline, DWORD timeout_ms) {
        STARTUPINFOA si{}; si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        std::string cl = cmdline;
        if (!wsm::runtime::create_owned_process_a(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                            nullptr, nullptr, &si, &pi)) return -1;
        DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms);
        if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    };
    // Flattens any backing chain, skips unused and zero clusters, compresses the rest (zstd).
    int rc = run("\"" + bin + "\" convert -c -m 8 -W -O qcow2 -o compression_type=zstd \"" + disk + "\" \"" + tmp + "\"",
                 3 * 60 * 60 * 1000);
    if (rc != 0 || run("\"" + bin + "\" check -q \"" + tmp + "\"", 30 * 60 * 1000) != 0) {
        fs::remove(tmp, ec);
        err = "The runtime's disk couldn't be compacted.";
        return false;
    }
    fs::remove(old, ec);
    fs::rename(disk, old, ec);
    if (ec) { fs::remove(tmp, ec); err = "The runtime's disk is in use."; return false; }
    fs::rename(tmp, disk, ec);
    if (ec) { std::error_code e2; fs::rename(old, disk, e2); err = "The compacted disk couldn't be put in place."; return false; }
    fs::remove(old, ec);
    if (before_bytes) *before_bytes = before;
    if (after_bytes) *after_bytes = fs::file_size(disk, ec);
    return true;
}

bool RuntimeHost::shutdown(std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (!pid()) return true;
    std::string r;
    qmp("{\"execute\":\"cont\"}", r);  // a paused guest can't hear the power button
    if (reims("stop " + vm_) != 0) { err = "The runtime didn't shut down cleanly."; return false; }
    return true;
}

std::string RuntimeHost::qemu_log_tail(size_t bytes) const {
    for (const char* rel : {"\\logs\\qemu.log", "\\qemu.log"}) {
        std::ifstream f(vm_dir_ + rel, std::ios::binary | std::ios::ate);
        if (!f) continue;
        const auto end = f.tellg();
        const auto want = static_cast<std::streamoff>(bytes);
        f.seekg(end > want ? end - want : std::streampos(0));
        return std::string(std::istreambuf_iterator<char>(f), {});
    }
    return {};
}

std::string RuntimeHost::graphics() const {
    std::ifstream toml(vm_dir_ + "\\vm.toml", std::ios::binary);
    return toml_graphics(std::string(std::istreambuf_iterator<char>(toml), {}));
}

bool RuntimeHost::switch_macos(bool to26, std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) { err = "macOS must be shut down first."; return false; }
    return switch_opencore(vm_dir_, to26, err);
}

bool RuntimeHost::is_macos27() const { return runtime_is_macos27(root_, vm_dir_); }

int RuntimeHost::gpu_fault() const {
    // The whole run's log (100-250 KB): after a loss the GPU library keeps logging failed work and
    // its statistics, which pushed the loss out of a 64 KB tail, and the loss was never acted on.
    return static_cast<int>(gpu_fault_in_log(qemu_log_tail(8 * 1024 * 1024)));
}

void RuntimeHost::record_graphics_fallback(const std::string& reason) const {
    std::ofstream(root_ + "\\runtime\\config\\graphics-fallback.json", std::ios::trunc)
        << "{\"reason\":\"" << reason << "\",\"time\":" << static_cast<long long>(time(nullptr)) << "}\n";
    wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Warn, "graphics")
        << "graphics: switched to VMware SVGA (" << reason << ")\n";
}

bool RuntimeHost::set_graphics(const std::string& mode, std::string& err, const std::function<void()>& ask_macos) {
    if (mode != "reims-vgpu" && mode != "vmware-svga") { err = "Unknown graphics mode."; return false; }
    if (!fs::exists(vm_dir_ + "\\vm.toml")) { err = "The macOS runtime isn't installed."; return false; }
    if (fs::exists(root_ + "\\runtime\\config\\setup-running")) { err = "macOS is still being set up."; return false; }
    if (mode == "vmware-svga" && is_macos27()) { err = "macOS 27 only runs with GPU acceleration."; return false; }
    std::error_code ec;
    if (graphics() == mode) {
        if (mode == "reims-vgpu") fs::remove(root_ + "\\runtime\\config\\graphics-fallback.json", ec);
        return true;
    }
    std::lock_guard<std::mutex> l(mu_);
    if (pid()) {
        std::string r;
        qmp("{\"execute\":\"cont\"}", r);
        if (ask_macos) ask_macos();
        if (reims("stop " + vm_) != 0) reims("stop " + vm_ + " --force");
    }
    // reims-ctl makes the OpenCore image again for the other graphics' drivers.
    std::string out;
    if (reims("set " + vm_ + " --graphics " + mode, &out) != 0) { err = "WSM couldn't change the graphics."; return false; }
    // When it can't, it only warns, and back on GPU acceleration macOS then has no driver for its GPU
    // (black or unaccelerated windows, #184). Make the image here, and say so if that fails too.
    if (mode == "reims-vgpu" && (out.find("update-opencore") != std::string::npos || out.find("lacks reims-vgpu") != std::string::npos)) {
        std::string again;
        if (reims("update-opencore " + vm_, &again) != 0) {
            wsm::core::LogTo(root_, "runtime.log", wsm::core::LogLevel::Error, "runtime") << "update-opencore failed:\n" << out << again << "\n";
            err = "GPU acceleration is set, but WSM couldn't add macOS's GPU drivers. Save a diagnostic report in Help.";
            return false;
        }
    }
    if (mode == "reims-vgpu") {
        fs::remove(root_ + "\\runtime\\config\\graphics-fallback.json", ec);
        fs::remove(root_ + "\\runtime\\config\\gpu-lost", ec);
    }
    return true;
}

} // namespace wsm::runtime
