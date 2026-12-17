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
// The QMP socket WSM needs in every extra-args set it gives reims-ctl, at <vm_dir>\qmp.sock:
// reims-ctl since 2026-12-14 keeps its own in %TEMP%, and WSM's status, pause, shutdown, setup
// screenshots and clicks all use this one. (A one-display VM's device, displays=1 without a
// connected state, is WSM's patch in reims-ctl's qemu.rs.)
inline std::string wsm_base_extra_args(const std::string& vm_dir) {
    return " -qmp " + qemu_extra_arg("unix:" + qemu_option_path(vm_dir) + "/qmp.sock,server=on,wait=off");
}
inline std::string payload_extra_args(const std::string& directory) {
    return "-drive " + qemu_extra_arg("if=none,id=wsmpayload,driver=vvfat,dir=" + qemu_option_path(directory) +
        ",fat-type=16,label=WSMPAYLOAD,read-only=on") +
        " -device usb-storage,bus=xhci.0,drive=wsmpayload,removable=on";
}
}
