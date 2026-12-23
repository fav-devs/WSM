#pragma once
// Graphics fallback: what the runtime's QEMU log says about the host GPU, and what to do.
//
// reims-vgpu draws macOS on the host GPU through Vulkan. Two failures leave macOS without a
// picture, and neither fixes itself:
//   - device lost (rt-device-lost): the GPU driver reset the Vulkan device, mostly AMD
//     integrated GPUs with 512 MB of dedicated memory and some Radeon cards (#147 #169 #184 #172).
//     Every app window stays black until QEMU restarts, and nothing makes the device again.
//   - below the floor (rt-refused-no-device): the GPU lacks Vulkan features the runtime needs
//     (Intel Iris Xe: shaderInt64, #193), or the translator refuses its device description
//     (GeForce GTX 1070, rt-refused-translation, #246). QEMU exits at start, so setup stops at 42 %.
//   - driver crash: the GPU driver itself faults on a graphics thread (Intel UHD 630's
//     igvk64.dll, #250) and QEMU ends a few minutes after every start.
// VMware SVGA draws without the GPU: slower, but every app shows. WSM switches to it by itself
// after a refusal at start or a second device loss, and Settings > Graphics switches back.
// A macOS 27 runtime is never switched: it only draws with the GPU (its OpenCore image is
// WSM's own, and reims-ctl would make a new one for the other graphics).
#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>

namespace wsm::runtime {

enum class GpuFault { None, DeviceLost, BelowFloor, NoVulkan, DriverCrash };

inline const char* gpu_fault_name(GpuFault f) {
    switch (f) {
        case GpuFault::DeviceLost: return "device-lost";
        case GpuFault::BelowFloor: return "below-floor";
        case GpuFault::NoVulkan: return "no-vulkan";
        case GpuFault::DriverCrash: return "driver-crash";
        default: return "none";
    }
}

// The newest fault in a QEMU log (reims-ctl starts a new log at every start).
inline GpuFault gpu_fault_in_log(const std::string& log) {
    auto last = [&](const char* s) {
        const auto p = log.rfind(s);
        return p == std::string::npos ? -1 : static_cast<long long>(p);
    };
    const long long lost = std::max(last("(rt-device-lost)"), last("rt's device is lost"));
    const long long floor = std::max({last("rt-refused-no-device"), last("below the runtime's floor"),
                                      last("MTLCreateSystemDefaultDevice: metal2vulkan-runtime refused it")});
    const long long novk = std::max(last("Unable to find a Vulkan driver"), last("vkCreateInstance failed"));
    // reims-vgpu reports a fault that ends QEMU on one line: "exception 0xc0000005 at igvk64.dll+...
    // ...; the process ends unless a handler takes it".
    long long crash = -1;
    const std::string mark = "reims-vgpu: exception 0x";
    for (size_t p = log.rfind(mark); p != std::string::npos; p = p ? log.rfind(mark, p - 1) : std::string::npos) {
        const auto eol = log.find('\n', p);
        const auto line = log.substr(p, eol == std::string::npos ? std::string::npos : eol - p);
        if (line.find("the process ends") != std::string::npos) { crash = static_cast<long long>(p); break; }
        if (p == 0) break;
    }
    const long long best = std::max({lost, floor, novk, crash});
    if (best < 0) return GpuFault::None;
    if (best == lost) return GpuFault::DeviceLost;
    if (best == crash) return GpuFault::DriverCrash;
    if (best == floor) return GpuFault::BelowFloor;
    return GpuFault::NoVulkan;
}

// vm.toml's top-level `graphics = "..."` (before the first [table]); reims-vgpu when absent.
inline std::string toml_graphics(const std::string& toml) {
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t end = toml.find('\n', pos);
        if (end == std::string::npos) end = toml.size();
        std::string line = toml.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        if (line[first] == '[') break;
        if (line.compare(first, 8, "graphics") != 0) continue;
        const auto eq = line.find('=', first + 8);
        if (eq == std::string::npos || line.find_first_not_of(" \t", first + 8) != eq) continue;
        const auto a = line.find('"', eq), b = line.rfind('"');
        if (a != std::string::npos && b > a) return line.substr(a + 1, b - a - 1);
    }
    return "reims-vgpu";
}

// `[logs] enabled = true` in vm.toml: without the log WSM can't see a lost GPU.
inline bool toml_logs_enabled(const std::string& toml) {
    bool in_logs = false;
    size_t pos = 0;
    while (pos < toml.size()) {
        size_t end = toml.find('\n', pos);
        if (end == std::string::npos) end = toml.size();
        std::string line = toml.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        if (line[first] == '[') { in_logs = line.compare(first, 6, "[logs]") == 0; continue; }
        if (!in_logs || line.compare(first, 7, "enabled") != 0) continue;
        return line.find("true", first + 7) != std::string::npos;
    }
    return false;
}

// What to do after a fault. `losses` counts device losses since GPU graphics were last chosen.
// StopMacos: shut macOS down cleanly. Left running on a lost device, the GPU library's host
// memory grew to ~43 GB overnight until Windows ended QEMU mid-write, and the macOS disk was
// damaged beyond repair, twice (#225; Windows then paged all that memory to the SSD, #234).
enum class GpuAction { Nothing, RestartOnGpu, UseCompatible, TellUser, StopMacos };
inline GpuAction gpu_action(GpuFault f, int losses, bool macos27) {
    if (f == GpuFault::None) return GpuAction::Nothing;
    // macOS 27 has no compatible graphics: a few restarts on the GPU, then stop it.
    if (macos27) {
        if (f != GpuFault::DeviceLost && f != GpuFault::DriverCrash) return GpuAction::TellUser;
        return losses <= 3 ? GpuAction::RestartOnGpu : GpuAction::StopMacos;
    }
    if (f == GpuFault::DeviceLost || f == GpuFault::DriverCrash) return losses <= 1 ? GpuAction::RestartOnGpu : GpuAction::UseCompatible;
    if (f == GpuFault::BelowFloor) return GpuAction::UseCompatible;
    return GpuAction::TellUser;   // no Vulkan at all: a driver to install, which the start error says
}

// runtime\config\gpu-lost: "losses time pid". QEMU's log keeps a loss until QEMU restarts, so a
// loss already counted for the same QEMU process isn't a new one.
struct GpuLosses { int losses = 0; long long time = 0; uint32_t pid = 0; bool counted = false; };
inline GpuLosses count_gpu_loss(const std::string& saved, long long now_s, uint32_t pid) {
    GpuLosses l;
    std::istringstream in(saved);
    in >> l.losses >> l.time >> l.pid;
    if (pid && l.pid == pid && l.losses > 0) return l;
    if (now_s - l.time > 24 * 3600) l.losses = 0;
    return {l.losses + 1, now_s, pid, true};
}
inline std::string gpu_losses_text(const GpuLosses& l) {
    return std::to_string(l.losses) + " " + std::to_string(l.time) + " " + std::to_string(l.pid) + "\n";
}

// QEMU's own memory (not macOS's RAM, which is mapped apart: ~2.7 GB is normal with GPU
// acceleration) past which it is leaking and macOS is shut down before Windows runs out and ends
// QEMU mid-write (#225): the larger of 8 GB and 45% of the PC's memory.
inline bool qemu_memory_runaway(uint64_t private_mb, uint64_t host_physical_mb) {
    const uint64_t limit = std::max<uint64_t>(8192, host_physical_mb * 45 / 100);
    return private_mb > limit;
}

// A hint for the GPU that lost its device: AMD and Intel integrated GPUs with little memory of
// their own lose it under macOS's compositor; more of it, set in the BIOS, stops that (#147).
inline std::string gpu_memory_hint(uint32_t vendor_id, uint64_t dedicated_vram_bytes) {
    const uint64_t mb = dedicated_vram_bytes >> 20;
    if (mb == 0 || mb >= 2048) return {};
    if (vendor_id == 0x1002)
        return "This AMD graphics has " + std::to_string(mb) + " MB of memory of its own. In the BIOS, set \"UMA Frame Buffer Size\" "
               "(AMD CBS > NBIO Common Options > GFX Configuration, or Advanced > Graphics) to 2G or 4G, then turn GPU "
               "acceleration back on.";
    if (vendor_id == 0x8086)
        return "This Intel graphics has " + std::to_string(mb) + " MB of memory of its own. If the BIOS offers \"DVMT Pre-Allocated\" "
               "or \"iGPU Memory\", raise it, then turn GPU acceleration back on.";
    return {};
}

} // namespace wsm::runtime
