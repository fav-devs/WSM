#include "wsm/macos27_build_runner.hpp"
#include "wsm/macos27.hpp"
#include "wsm/runtime_host.hpp"
#include "wsm/window_streamer.hpp"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace wsm::runtime {
namespace {

std::string read_text(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}

int64_t now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The build's scripts are the guest payload's own (src/wsm-guest/macos27), run as root through
// `wsmg macos27 ...` (macos27.hpp, docs/guest-bundle.md): nothing is copied into macOS by hand.

} // namespace

Macos27Builder::Macos27Builder(std::string wsm_root, RuntimeHost& runtime, WindowStreamer& streamer)
    : root_(std::move(wsm_root)), runtime_(runtime), streamer_(streamer) {
    const std::string saved = read_text(config(kBuildState));
    step_ = build_state_field(saved, "step");
    state_ = build_state_field(saved, "state");
    error_ = build_state_field(saved, "error");
    detail_ = build_state_field(saved, "detail");
}

Macos27Builder::~Macos27Builder() {
    if (worker_.joinable()) worker_.detach();
}

std::string Macos27Builder::config(const std::string& name) const {
    return root_ + "\\runtime\\config\\" + name;
}

void Macos27Builder::save(const std::string& step, const std::string& state, const std::string& err) {
    std::lock_guard<std::mutex> l(mu_);
    step_ = step; state_ = state; error_ = err;
    if (state != "running") detail_.clear();
    std::ofstream(config(kBuildState), std::ios::trunc) << build_state_json(step_, state_, error_, detail_) << "\n";
    std::ofstream(root_ + "\\logs\\runtime.log", std::ios::app)
        << "macOS 27 build: " << step << " " << state << (err.empty() ? "" : ": " + err) << "\n";
}

void Macos27Builder::set_detail(const std::string& d) {
    std::lock_guard<std::mutex> l(mu_);
    detail_ = d.substr(0, 200);
}

std::string Macos27Builder::status_json() const {
    std::lock_guard<std::mutex> l(mu_);
    const int i = build_step_index(step_);
    const std::string label = i >= 0 ? build_steps()[static_cast<size_t>(i)].label : "";
    return "{\"busy\":" + std::string(busy_.load() ? "true" : "false") + ",\"step\":\"" + build_json_escape(step_) +
           "\",\"index\":" + std::to_string(i) + ",\"count\":" + std::to_string(build_steps().size()) +
           ",\"label\":\"" + build_json_escape(label) + "\",\"state\":\"" + build_json_escape(state_) +
           "\",\"error\":\"" + build_json_escape(error_) + "\",\"detail\":\"" + build_json_escape(detail_) + "\"}";
}

bool Macos27Builder::start(std::string& err) {
    if (busy_.exchange(true)) { err = "macOS 27 is already being built."; return false; }
    int from = 0;
    {
        std::lock_guard<std::mutex> l(mu_);
        if (state_ == "done") { busy_ = false; err = "macOS 27 is already built."; return false; }
        if (state_ == "failed" || state_ == "running") from = std::max(0, build_step_index(step_));
    }
    if (worker_.joinable()) worker_.join();
    std::ofstream(config(kBuildMarker)) << "building\n";
    worker_ = std::thread([this, from] { run(from); });
    return true;
}

void Macos27Builder::resume_if_interrupted() {
    bool running;
    { std::lock_guard<std::mutex> l(mu_); running = state_ == "running"; }
    std::string err;
    if (running) start(err);
}

void Macos27Builder::run(int from) {
    const auto& steps = build_steps();
    for (size_t i = static_cast<size_t>(from); i < steps.size(); ++i) {
        const auto& s = steps[i];
        save(s.id, "running", "");
        set_detail("");
        std::string err;
        const bool ok = s.guest ? guest_step(static_cast<int>(i), err) : host_step(s.id, err);
        if (!ok) {
            save(s.id, "failed", err.empty() ? "The step stopped without a reason." : err);
            std::error_code ec;
            fs::remove(config(kBuildMarker), ec);
            busy_ = false;
            return;
        }
    }
    save("finish", "done", "");
    std::error_code ec;
    fs::remove(config(kBuildMarker), ec);
    busy_ = false;
}

bool Macos27Builder::wait_ssh(int minutes, std::string* version) {
    const int64_t until = now_s() + minutes * 60;
    while (now_s() < until) {
        std::string v;
        if (streamer_.guest_exec("sw_vers -productVersion", &v, 20000) == 0 && !trim(v).empty()) {
            if (version) *version = trim(v);
            return true;
        }
        Sleep(10000);
    }
    return false;
}

bool Macos27Builder::reboot(std::string& err) {
    set_detail("Restarting macOS");
    streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
    if (!runtime_.shutdown(err)) return false;
    if (!runtime_.ensure_running(err)) return false;
    return true;
}

bool Macos27Builder::check_wsmg(std::string& err) {
    const int rc = streamer_.guest_exec(macos27_probe_command(), nullptr, 60000);
    if (rc == 0) return true;
    if (rc == kMacos27NoWsmg || rc == kMacos27OldWsmg)
        err = "The WSM tools in macOS (wsmg) are missing or too old for the macOS 27 build. Update them "
              "(Settings > General > WSM tools in macOS), then start the build again.";
    else
        err = "WSM couldn't reach macOS over SSH.";
    return false;
}

bool Macos27Builder::guest_step(int index, std::string& err) {
    const BuildStep& s = build_steps()[static_cast<size_t>(index)];

    const int64_t until = now_s() + s.minutes * 60;
    // macOS may still be starting (SSH up, sudo slow) or busy: a few tries before giving up.
    std::string version;
    if (!wait_ssh(15, &version)) { err = "macOS didn't answer over SSH."; return false; }
    if (!is_macos27_or_later(version) && version.rfind("26.", 0) != 0) {
        err = "macOS 27 is built from macOS 26; this runtime runs macOS " + version + ".";
        return false;
    }
    if (!check_wsmg(err)) return false;
    bool restarted = false;
    for (int attempt = 0;; ++attempt) {
        std::string out;
        streamer_.guest_exec(macos27_wsmg_command(std::string("build ") + s.id), &out, s.background ? 120000 : static_cast<uint32_t>(s.minutes) * 60000);
        BuildLine line = parse_build_output(out, s.id);
        if (line.kind == BuildLine::None) {
            if (attempt >= 3 || now_s() > until) {
                err = "macOS didn't run WSM's build script (" + trim(out).substr(0, 160) + ").";
                return false;
            }
            Sleep(30000);
            wait_ssh(15, nullptr);
            continue;
        }
        if (line.kind == BuildLine::Fail) { err = line.detail; return false; }
        if (line.kind == BuildLine::Ok) {
            if (line.reboot) {
                // sip: the relaxed setting applies from the next start; run the step again then,
                // and it reports a plain OK.
                if (attempt >= 2) { err = "macOS kept the old start-up setting after a restart."; return false; }
                if (!reboot(err)) return false;
                if (!wait_ssh(30, nullptr)) { err = "macOS didn't come back after the restart."; return false; }
                continue;
            }
            return true;
        }
        // Started or already running in the background: poll its status.
        for (;;) {
            if (now_s() > until) { err = "The step took far longer than expected."; return false; }
            Sleep(30000);
            std::string st;
            if (streamer_.guest_exec(macos27_wsmg_command(std::string("status ") + s.id), &st, 60000) != 0 && st.empty()) {
                set_detail("Waiting for macOS to answer");
                continue;
            }
            BuildLine p = parse_build_output(st, s.id);
            if (p.kind == BuildLine::Running) { set_detail(p.detail); continue; }
            if (p.kind == BuildLine::Ok) return true;
            if (p.kind == BuildLine::Fail) {
                // "stopped without a result": macOS restarted under it (Windows slept, WSM was
                // closed); run it once more, it carries on from its own files.
                if (!restarted && p.detail.find("without a result") != std::string::npos) { restarted = true; break; }
                err = p.detail;
                return false;
            }
        }
    }
}

bool Macos27Builder::host_step(const std::string& id, std::string& err) {
    const std::string vm_dir = runtime_.vm_dir();
    if (id == "preflight") {
        if (runtime_.status().state == RtState::NotInstalled || !fs::exists(config("runtime-ready.json"))) {
            err = "Set up macOS first."; return false;
        }
        if (runtime_.graphics() != "reims-vgpu") {
            err = "macOS 27 needs GPU acceleration. Switch Settings > Graphics to GPU first."; return false;
        }
        std::error_code ec;
        const auto space = fs::space(vm_dir, ec);
        uint64_t have = ec ? 0 : space.available;
        if (runtime_.has_work_disk()) have += fs::file_size(vm_dir + "\\" + kWorkDisk, ec);
        if (have < kBuildFreeGiB << 30) {
            err = "macOS 27 needs about " + std::to_string(kBuildFreeGiB) + " GB free on the runtime's drive (" +
                  std::to_string(have >> 30) + " GB free).";
            return false;
        }
        if (!runtime_.ensure_running(err)) return false;
        std::string version;
        if (!wait_ssh(20, &version)) { err = "macOS didn't answer over SSH."; return false; }
        if (is_macos27_or_later(version)) { err = "This runtime already runs macOS " + version + "."; return false; }
        if (version.rfind("26.", 0) != 0) { err = "macOS 27 is built from macOS 26; this runtime runs macOS " + version + "."; return false; }
        // Room for 27 inside 26's own disk, now rather than at laydown, hours later.
        if (!check_wsmg(err)) return false;
        std::string out;
        streamer_.guest_exec(macos27_wsmg_command("build space"), &out, 120000);
        const BuildLine line = parse_build_output(out, "space");
        if (line.kind == BuildLine::Fail) { err = line.detail; return false; }
        if (line.kind != BuildLine::Ok) { err = "macOS didn't say how much space its disk has (" + trim(out).substr(0, 160) + ")."; return false; }
        return true;
    }
    if (id == "workdisk") {
        if (runtime_.has_work_disk()) return true;
        set_detail("Shutting down macOS");
        streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
        if (!runtime_.shutdown(err)) return false;
        // 26's OpenCore configuration, kept for Recovery: activation makes 27's the active one.
        std::error_code ec;
        const std::string rec = vm_dir + "\\" + kRecoveryOpenCore;
        if (!fs::exists(rec)) {
            // The image vm.toml starts from: reims-ctl can switch it while it updates the guest kexts.
            std::string oc = toml_opencore(read_text(vm_dir + "\\vm.toml"));
            if (oc.empty()) oc = "opencore.qcow2";
            if (oc.size() < 6 || oc.compare(oc.size() - 6, 6, ".qcow2") != 0 || oc.find_first_of("\\/") != std::string::npos) {
                err = "macOS 26 starts from " + oc + ", not a qcow2 image in its folder; WSM can't keep it for Recovery.";
                return false;
            }
            fs::copy_file(vm_dir + "\\" + oc, rec, ec);
            if (ec) { err = "WSM couldn't keep a copy of macOS 26's start-up files."; return false; }
        }
        if (!runtime_.set_work_disk(true, err)) return false;
        if (!runtime_.ensure_running(err)) return false;
        if (!wait_ssh(30, nullptr)) { err = "macOS didn't come back with the work disk."; return false; }
        return true;
    }
    if (id == "firstboot") {
        std::string version;
        if (wait_ssh(1, &version) && is_macos27_or_later(version)) return true;   // resumed after it booted
        if (!reboot(err)) return false;
        set_detail("macOS 27 starts slowly the first time (up to an hour on a hard disk)");
        if (!wait_ssh(90, &version)) { err = "macOS 27 didn't finish starting."; return false; }
        if (!is_macos27_or_later(version)) {
            err = "macOS " + version + " started instead of macOS 27. macOS 26 still works; send WSM's diagnostics.";
            return false;
        }
        return true;
    }
    if (id == "finish") {
        std::string version;
        if (!wait_ssh(30, &version) || !is_macos27_or_later(version)) {
            if (!runtime_.has_work_disk()) return true;   // finished already, macOS just not up
            err = "macOS 27 isn't running."; return false;
        }
        // The performance profile (services a VM doesn't need) and the mounts 27 skips.
        set_detail("Tuning macOS 27");
        std::string out;
        // The payload's copy (`wsmg macos27 tune`) once WSM has installed one in 27; until then the
        // copy the build's data step put in 27's /Library/WSM.
        if (streamer_.guest_exec(macos27_probe_command(), nullptr, 60000) == 0)
            streamer_.guest_exec(macos27_wsmg_command("tune"), &out, 30 * 60000);
        else
            streamer_.guest_exec("sudo -n bash /Library/WSM/wsm27-tune.sh", &out, 30 * 60000);
        std::ofstream(root_ + "\\logs\\macos27-tune.log", std::ios::trunc) << out;
        set_detail("Removing the work disk");
        streamer_.guest_exec("sudo -n shutdown -h now", nullptr, 15000);
        if (!runtime_.shutdown(err)) return false;
        if (!runtime_.set_work_disk(false, err)) return false;
        std::ofstream(config("macos27.json"), std::ios::trunc)
            << "{\"checked\":true,\"macos27\":true,\"version\":\"" << build_json_escape(version)
            << "\",\"has26\":true,\"frees_mb\":0,\"removed\":false,\"recovery_kept\":false,\"recovery_file\":"
            << (fs::exists(vm_dir + "\\" + kRecoveryOpenCore) ? "true" : "false") << ",\"error\":\"\"}\n";
        std::string e2;
        runtime_.ensure_running(e2);
        return true;
    }
    err = "Unknown step " + id + ".";
    return false;
}

} // namespace wsm::runtime
