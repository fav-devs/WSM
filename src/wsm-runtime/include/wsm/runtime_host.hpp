#pragma once
// RuntimeHost — the single owner of the macOS runtime's lifecycle.
//
// Every start and stop goes through reims-ctl, so there is exactly one definition of the
// runtime (vm.toml) and one QEMU command line. (The older VmManager built a second, different
// command line; two launch paths let a second runtime start on the same disk.)
//
// Fast app start. A full RAM snapshot (QMP savevm/loadvm) is not available: the GPU device,
// reims-graphics-pci, registers a migration blocker because its state lives in the host GPU.
// So WSM keeps the runtime warm instead:
//   - Running: an app is open.
//   - Paused (QMP "stop"): no app open; vCPUs stop, so no CPU is used. Resume is instant.
//   - Off: after a longer idle period, the runtime shuts down cleanly and its memory is freed.
//     The next app start boots macOS (cold start).
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace wsm::runtime {

enum class RtState { NotInstalled, Off, Starting, Running, Paused, Stopping };

struct RtStatus {
    RtState state = RtState::Off;
    uint32_t pid = 0;
    uint64_t working_set_mb = 0;
    uint64_t private_mb = 0;     // QEMU's own memory (macOS's RAM is mapped apart): what a leak grows
    bool qmp_reachable = false;
    std::string qmp_socket;     // the socket status() asked (qmp_locate.hpp)
    std::string qmp_from;       // where it was found: own, vm.toml, vm dir, reims-ctl temp, expected
};

class RuntimeHost {
public:
    explicit RuntimeHost(std::string wsm_root, std::string vm = "wsm-default");

    RtStatus status() const;
    // Running afterwards (resumes a paused runtime or boots one). Returns ms taken.
    bool ensure_running(std::string& err, uint64_t* took_ms = nullptr);
    bool pause(std::string& err);
    bool resume(std::string& err);
    bool shutdown(std::string& err);           // graceful, falls back to power-off after timeout
    // Runtime stopped: rewrites its disk image without the free space (and compressed), which
    // takes a 128 GB-sized image of ~25 GB of data down to roughly 10 GB. Minutes; keeps the
    // old file until the new one is complete and checked.
    bool compact(std::string& err, uint64_t* before_bytes = nullptr, uint64_t* after_bytes = nullptr);
    // WSM's QEMU profile for this runtime ("1", "2-trial", "2", "2-ahci"; see apply_profile).
    std::string profile_state() const;
    // After a boot on a trial profile: keep it when macOS came up, else go back to SATA.
    void confirm_disk_profile(bool came_up);
    bool qmp(const std::string& json, std::string& resp, uint32_t timeout_ms = 3000) const;
    std::string vm_dir() const { return vm_dir_; }
    // QEMU's process id from qemu.pid, 0 when it is not this WSM's QEMU running (cheap: no QMP; for once-a-second use).
    uint32_t qemu_pid() const { return pid(); }
    // QEMU of this VM, else of the single other VM under vms\ that runs (a clone); 0 if none or several
    // (bus::mem::choose_qemu_pid). For `wsm memory verify` on a clone.
    uint32_t memory_qemu_pid() const;
    // name= of the wsm-bus-pci device in the vm.toml of the VM whose QEMU runs (as memory_qemu_pid picks it), "" if none.
    std::string bus_device_name() const;
    // Settings > Resources: CPU cores and memory for the runtime, from vm.toml.
    void resources(int& cpus, uint64_t& memory_mib) const;
    // Saves new values; they apply at the runtime's next start.
    bool set_resources(int cpus, uint64_t memory_mib, std::string& err);
    // Graphics adapter (experimental): "" = Auto, else "vendor:device" (MESA_VK_DEVICE_SELECT in vm.toml's extra_env).
    std::string gpu_select() const;
    bool set_gpu_select(const std::string& setting, std::string& err);
    // The QMP socket wsmd talks to (qmp_locate.hpp): WSM's own wsm-ctl.sock, else the one reims-ctl made.
    std::string qmp_socket() const;
    // Resource profiles: called right before every cold start (the runtime is off). Return true with the
    // CPU/memory the runtime must start with; they are written to vm.toml when they differ.
    using StartSizeProvider = std::function<bool(int& cpus, uint64_t& memory_mib)>;
    void set_start_size_provider(StartSizeProvider f) { start_size_provider_ = std::move(f); }
    // Called after a cold start succeeded with the CPU/memory vm.toml held at that moment.
    using StartedCallback = std::function<void(int cpus, uint64_t memory_mib)>;
    void set_started_callback(StartedCallback f) { started_cb_ = std::move(f); }
    // Settings > Network: extra QEMU arguments for the LAN card (empty in NAT mode), asked at every cold start.
    using NetArgsProvider = std::function<std::string()>;
    void set_net_args_provider(NetArgsProvider f) { net_args_ = std::move(f); }
    // Settings > Microphone (off by default): extra QEMU arguments for a second, duplex sound card; empty when off.
    using AudioArgsProvider = std::function<std::string()>;
    void set_audio_args_provider(AudioArgsProvider f) { audio_args_ = std::move(f); }
    // Virtual devices (docs/virtual-devices.md): called once per cold start, just before QEMU starts.
    void set_devices_args_provider(AudioArgsProvider f) { devices_args_ = std::move(f); }
    // Called once QEMU is up (after a cold start), e.g. to start wsm-netbridge and replay port forwards.
    void set_after_start_callback(std::function<void()> f) { after_start_ = std::move(f); }
    // The Mac screen's size, "<width>x<height>" (vm.toml [display] resolution), applied at the
    // next start. macOS draws a sharp HiDPI desktop on its own from 3840 pixels wide. The runtime's
    // display has no window, so the size also goes to reims-vgpu as REIMS_VGPU_HEADLESS_MODE.
    std::string display_resolution() const;
    bool set_display_resolution(const std::string& resolution, std::string& err);
    // Graphics (graphics_fallback.hpp): "reims-vgpu" (GPU acceleration) or "vmware-svga"
    // (compatible, no GPU). Switching stops a running runtime; it starts again on the next app.
    std::string graphics() const;
    // ask_macos shuts macOS down over SSH first: the power button alone can wait forever on an
    // unsaved-document dialog, and QEMU is ended by force when macOS is still up after it.
    bool set_graphics(const std::string& mode, std::string& err, const std::function<void()>& ask_macos = {});
    // A macOS 27 runtime (it keeps 26's OpenCore image for Recovery): GPU only.
    bool is_macos27() const;
    // Which of the two starts (opencore_switch.hpp). macOS must be shut down.
    bool switch_macos(bool to26, std::string& err);
    // The newest GPU fault in the current QEMU log, a wsm::runtime::GpuFault.
    int gpu_fault() const;
    std::string qemu_log_tail(size_t bytes) const;
    // runtime\config\graphics-fallback.json: WSM chose VMware SVGA by itself, and why.
    void record_graphics_fallback(const std::string& reason) const;
    // Building macOS 27 (macos27_build.cpp): a temporary second disk, created empty and attached
    // (attach true) or detached and deleted (attach false). The runtime must be off.
    bool set_work_disk(bool attach, std::string& err);
    bool has_work_disk() const;

private:
    int reims(const std::string& args, std::string* out = nullptr) const;
    void apply_profile();   // before every cold start: WSM's QEMU options (VNC frames, zero detection, the work disk ...)
    // Moves the SSH forward to a free port when another program holds the configured one.
    void ensure_free_ssh_port();
    uint32_t pid() const;

    bool set_resources_locked(int cpus, uint64_t memory_mib, std::string& err);
    std::string root_, vm_, vm_dir_, reims_ctl_;
    mutable std::mutex mu_;
    StartSizeProvider start_size_provider_;
    StartedCallback started_cb_;
    NetArgsProvider net_args_;
    AudioArgsProvider audio_args_;
    AudioArgsProvider devices_args_;
    std::function<void()> after_start_;
};

const char* rt_state_name(RtState s);

// The QMP socket of the VM in `vm_dir` (qmp_locate.hpp; cached for 3 s). `from` says where it was found: "own",
// "vm.toml", "vm dir", "reims-ctl temp" or "expected" (not there yet).
std::string locate_qmp_socket(const std::string& vm_dir, std::string* from = nullptr);

} // namespace wsm::runtime
