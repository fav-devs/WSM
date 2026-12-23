#pragma once
#include <fstream>
#include <iterator>
#include <string>

namespace wsm::runtime {
inline std::string qemu_extra_arg(const std::string& value) {
    std::string quoted = "'";
    for (char c : value) quoted += c == '\'' ? "'\\''" : std::string(1, c);
    return quoted + "'";
}
inline std::string qemu_option_path(std::string value) {
    std::string result;
    for (char c : value) {
        if (c == '\\') c = '/';
        result += c;
        if (c == ',') result += ',';
    }
    return result;
}
// The QMP socket WSM needs in every extra-args set it gives reims-ctl, <vm_dir>\wsm-ctl.sock: WSM's own,
// so its status, pause, shutdown, setup screenshots and clicks never depend on where reims-ctl puts its
// socket (qmp_locate.hpp finds the one in use).
inline constexpr const char* kOwnQmpSocket = "wsm-ctl.sock";
inline std::string wsm_base_extra_args(const std::string& vm_dir) {
    return " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(vm_dir) + "/" + kOwnQmpSocket + ",server=on,wait=off");
}
// The runtime's own options, from the 96 % first boot on (RuntimeHost keeps them up to date later).
inline std::string first_boot_extra_args(const std::string& vm_dir) {
    const std::string d = qemu_option_path(vm_dir);
    return "-vnc 127.0.0.1:15,display=gfx -set drive.disk.detect-zeroes=on -set drive.disk.l2-cache-size=32M"
           " -qmp " + qemu_extra_arg("unix:" + d + "/wsm-in.sock,server=on,wait=off") +
           " -qmp " + qemu_extra_arg("unix:" + d + "/wsm-cap.sock,server=on,wait=off") +
           wsm_base_extra_args(vm_dir);
}
// Does vm.toml give QEMU WSM's own QMP socket? One written by an older WSM doesn't, and then setup may
// not see a runtime that is running.
inline bool has_wsm_qmp(const std::string& toml, const std::string& vm_dir) {
    return toml.find("unix:" + qemu_option_path(vm_dir) + "/" + kOwnQmpSocket) != std::string::npos;
}
// The extra args to set before setup starts the VM, or "" when vm.toml's are right already.
inline std::string setup_extra_args(const std::string& toml, const std::string& vm_dir) {
    const bool account_stage = toml.find("wsmpayload") != std::string::npos || toml.find("wsm-cap.sock") != std::string::npos;
    const bool installing = toml.find("cache.no-flush=on") != std::string::npos;
    if ((account_stage || installing) && has_wsm_qmp(toml, vm_dir)) return {};
    // Past the install the disk holds macOS: options that flush, never the install's no-flush.
    if (account_stage) return first_boot_extra_args(vm_dir);
    return "-set drive.disk.l2-cache-size=32M -set drive.disk.cache.no-flush=on" + wsm_base_extra_args(vm_dir);
}
inline std::string payload_extra_args(const std::string& directory) {
    return "-drive " + qemu_extra_arg("if=none,id=wsmpayload,driver=vvfat,dir=" + qemu_option_path(directory) +
        ",fat-type=16,label=WSMPAYLOAD,read-only=on") +
        " -device usb-storage,bus=xhci.0,drive=wsmpayload,removable=on";
}
}
