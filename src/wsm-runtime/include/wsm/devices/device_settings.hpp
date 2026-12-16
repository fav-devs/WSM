#pragma once
// device_settings.hpp - the virtual-device settings (docs/virtual-devices.md): what wsmd stores in
// runtime\config\devices.json, serves at GET/POST /api/settings/devices, and what the Wsmfile's [devices] section and
// the Manager's Devices page set. Pure C++20, tested on Linux (tests/bus/wsm_device_settings_tests.cpp).
//
// Everything is off by default: the WSM bus and the UVC camera are QEMU devices that exist only in a QEMU rebuilt with
// packaging/qemu/wsm-bus and packaging/qemu/wsm-uvc, so wsmd also checks that the QEMU it runs has them
// (qemu_args(): a device QEMU does not know is left out instead of stopping macOS from starting).
// Audio and camera changes apply at the next start of macOS (QEMU devices); input rules and USB choices apply at once.
#include <map>
#include <string>
#include <vector>

#include "../mini_json.hpp"
#include "input/policy.hpp"
#include "usb/dedicated.hpp"

namespace wsm::devices {

struct DeviceSettings {
    bool bus = false;                    // the WSM bus device (implied by audio/input/status)
    struct {
        bool enabled = false;            // "WSM Speakers" / "WSM Microphone" on the Mac
        std::string output = "default";  // Windows playback device (friendly name) or "default"
        std::string input = "default";   // Windows microphone (friendly name), "default", or "off"
    } audio;
    struct {
        std::string mode = "off";        // "off" | "uvc" (QEMU USB webcam, default route) | "extension" (CMIO extension)
        std::string device = "default";  // Windows camera (friendly name) or "default"
        std::string transfer = "iso";    // "iso" | "bulk" (uvc only)
    } camera;
    bool wifi_status = false;            // the PC's Wi-Fi name/signal for a Mac status item (cosmetic)
    struct {
        std::string mode = "off";        // "off" | "virtual" (QEMU wsm-bt USB dongle, controller emulated by wsmd over WinRT)
        std::string identity = "bcm20702";   // USB identity: "bcm20702" | "apple" | "intel" | "generic" (wsm-bt.c's table)
        std::string layout;                  // "" (the identity's) | "bluetooth" | "broadcom" | "composite" (wsm-bt.c)
        std::string product;                 // "" (the identity's, "Bluetooth USB Host Controller") | the USB product string,
                                             // macOS's name for the device: [A-Za-z0-9._-], at most 31 (wsm-bt.c)
    } bluetooth;
    struct {
        bool enabled = false;            // share Windows input devices as native HID devices
        std::vector<input::InputRule> rules;   // empty: the defaults (pads while focused, keyboards/mice off)
    } input;

    bool bus_needed() const { return bus || audio.enabled || camera.mode == "extension" || wifi_status || input.enabled; }
};

inline std::string rules_json(const std::vector<input::InputRule>& rules) {
    std::string o = "[";
    for (size_t i = 0; i < rules.size(); i++)
        o += std::string(i ? "," : "") + "{\"match\":" + runtime::mj::quote(rules[i].match) + ",\"forward\":" +
             runtime::mj::quote(input::forward_name(rules[i].forward)) + "}";
    return o + "]";
}

inline std::string to_json(const DeviceSettings& s) {
    using runtime::mj::quote;
    auto b = [](bool v) { return v ? "true" : "false"; };
    return std::string("{\"bus\":") + b(s.bus) + ",\"audio\":{\"enabled\":" + b(s.audio.enabled) + ",\"output\":" + quote(s.audio.output) +
           ",\"input\":" + quote(s.audio.input) + "},\"camera\":{\"mode\":" + quote(s.camera.mode) + ",\"device\":" + quote(s.camera.device) +
           ",\"transfer\":" + quote(s.camera.transfer) + "},\"wifi_status\":" + b(s.wifi_status) + ",\"bluetooth\":{\"mode\":" + quote(s.bluetooth.mode) +
           ",\"identity\":" + quote(s.bluetooth.identity) + ",\"layout\":" + quote(s.bluetooth.layout) + ",\"product\":" + quote(s.bluetooth.product) + "},\"input\":{\"enabled\":" + b(s.input.enabled) +
           ",\"rules\":" + rules_json(s.input.rules) + "}}";
}

// Applies the fields present in `json` (a POST body or the stored file) onto `s`. Returns "" or the first problem;
// on a problem `s` is left unchanged.
inline std::string merge_json(DeviceSettings& s, const std::string& json) {
    runtime::mj::Value v;
    if (!runtime::mj::parse(json, v) || !v.is_obj()) return "expected a JSON object";
    DeviceSettings n = s;
    auto name_ok = [](const std::string& x) { return !x.empty() && x.size() <= 200; };
    for (const auto& [k, val] : v.o) {
        if (k == "usb_remember") {
            continue;   // handled by the caller: the USB manager keeps remembered choices (usb-choices.json)
        } else if (k == "bus" || k == "wifi_status") {
            if (val.t != runtime::mj::Value::T::Bool) return k + " must be true or false";
            (k == "bus" ? n.bus : n.wifi_status) = val.b;
        } else if (k == "audio") {
            if (!val.is_obj()) return "audio must be an object";
            for (const auto& [ak, av] : val.o) {
                if (ak == "enabled") {
                    if (av.t != runtime::mj::Value::T::Bool) return "audio.enabled must be true or false";
                    n.audio.enabled = av.b;
                } else if (ak == "output" || ak == "input") {
                    if (!av.is_str() || !name_ok(av.s)) return "audio." + ak + " must be a device name or \"default\"";
                    if (ak == "output" && av.s == "off") return "audio.output cannot be \"off\" (turn audio.enabled off instead)";
                    (ak == "output" ? n.audio.output : n.audio.input) = av.s;
                } else {
                    return "unknown key audio." + ak;
                }
            }
        } else if (k == "camera") {
            if (!val.is_obj()) return "camera must be an object";
            for (const auto& [ck, cv] : val.o) {
                if (!cv.is_str()) return "camera." + ck + " must be a string";
                if (ck == "mode") {
                    if (cv.s != "off" && cv.s != "uvc" && cv.s != "extension") return "camera.mode must be off, uvc or extension";
                    n.camera.mode = cv.s;
                } else if (ck == "device") {
                    if (!name_ok(cv.s)) return "camera.device must be a camera name or \"default\"";
                    n.camera.device = cv.s;
                } else if (ck == "transfer") {
                    if (cv.s != "iso" && cv.s != "bulk") return "camera.transfer must be iso or bulk";
                    n.camera.transfer = cv.s;
                } else {
                    return "unknown key camera." + ck;
                }
            }
        } else if (k == "bluetooth") {
            if (!val.is_obj()) return "bluetooth must be an object";
            for (const auto& [bk, bv] : val.o) {
                if (!bv.is_str()) return "bluetooth." + bk + " must be a string";
                if (bk == "mode") {
                    if (bv.s != "off" && bv.s != "virtual") return "bluetooth.mode must be off or virtual";
                    n.bluetooth.mode = bv.s;
                } else if (bk == "identity") {
                    if (bv.s != "bcm20702" && bv.s != "apple" && bv.s != "intel" && bv.s != "generic")
                        return "bluetooth.identity must be bcm20702, apple, intel or generic";
                    n.bluetooth.identity = bv.s;
                } else if (bk == "layout") {
                    if (!bv.s.empty() && bv.s != "bluetooth" && bv.s != "broadcom" && bv.s != "composite")
                        return "bluetooth.layout must be empty, bluetooth, broadcom or composite";
                    n.bluetooth.layout = bv.s;
                } else if (bk == "product") {
                    // one QEMU argument word: no spaces or commas (the identities' default has spaces, so it is not settable)
                    bool ok = bv.s.size() <= 31;
                    for (char c : bv.s)
                        ok = ok && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-');
                    if (!ok) return "bluetooth.product must be at most 31 of A-Z a-z 0-9 . _ -";
                    n.bluetooth.product = bv.s;
                } else {
                    return "unknown key bluetooth." + bk;
                }
            }
        } else if (k == "input") {
            if (!val.is_obj()) return "input must be an object";
            for (const auto& [ik, iv] : val.o) {
                if (ik == "enabled") {
                    if (iv.t != runtime::mj::Value::T::Bool) return "input.enabled must be true or false";
                    n.input.enabled = iv.b;
                } else if (ik == "rules") {
                    if (!iv.is_arr()) return "input.rules must be an array";
                    if (iv.a.size() > 64) return "input.rules has more than 64 entries";
                    std::vector<input::InputRule> rules;
                    for (const auto& r : iv.a) {
                        input::InputRule ir;
                        if (!r.is_obj() || !input::valid_match(r.str("match")) || !input::parse_forward(r.str("forward"), ir.forward))
                            return "input.rules entries are {\"match\": keyboard|mouse|gamepad|*|vvvv:pppp|xinput:N|path:..., \"forward\": off|focused|always}";
                        ir.match = r.str("match");
                        rules.push_back(ir);
                    }
                    n.input.rules = std::move(rules);
                } else {
                    return "unknown key input." + ik;
                }
            }
        } else {
            return "unknown key " + k;
        }
    }
    s = std::move(n);
    return "";
}

// The friendly name to use from a list: exact match, else case-insensitive, else "" (= the Windows default device).
inline std::string pick_by_name(const std::string& want, const std::vector<std::string>& names) {
    if (want.empty() || want == "default") return "";
    for (const auto& n : names)
        if (n == want) return n;
    std::string w = input::lower(want);
    for (const auto& n : names)
        if (input::lower(n) == w) return n;
    return "";
}

// True if `qemu -device help` output lists the device (lines look like: name "wsm-bus-pci", bus PCI, desc "...").
inline bool device_help_has(const std::string& help, const std::string& device) {
    return help.find("name \"" + device + "\"") != std::string::npos;
}

// The QEMU arguments for the devices. `uvc_ready`: the camera mailbox exists (wsmd made it just before); `bt_ready`: the
// Bluetooth link exists (likewise). Devices QEMU does not know are left out, and `skipped` says which (for the log and
// the Manager).
// `balloon`: adaptive memory's host half (memory.json "release", docs/adaptive-memory.md). Anything but "off" needs the
// bus; the mode is always written out, because wsm-bus-pci builds before the trim modes defaulted to discard, which
// hung the guest on WSM's shared-section RAM. This is the vm.toml flag: reims-ctl starts QEMU with these arguments.
inline std::string qemu_args(const DeviceSettings& s, const std::string& vm_name, const std::string& device_help, bool uvc_ready,
                             std::vector<std::string>* skipped = nullptr, const std::string& balloon = "off", bool bt_ready = false) {
    std::string o;
    if (s.bus_needed() || balloon != "off") {
        if (device_help_has(device_help, "wsm-bus-pci")) o += "-device wsm-bus-pci,name=" + vm_name + ",balloon=" + balloon;
        else if (skipped) skipped->push_back("wsm-bus-pci (this QEMU was built without it)");
    }
    if (s.camera.mode == "uvc") {
        if (!device_help_has(device_help, "wsm-uvc")) {
            if (skipped) skipped->push_back("wsm-uvc (this QEMU was built without it)");
        } else if (!uvc_ready) {
            if (skipped) skipped->push_back("wsm-uvc (no camera mailbox: camera missing, busy or not allowed)");
        } else {
            o += std::string(o.empty() ? "" : " ") + "-device wsm-uvc,bus=xhci.0,name=" + vm_name + ",transfer=" + s.camera.transfer;
        }
    }
    if (s.bluetooth.mode == "virtual") {
        if (!device_help_has(device_help, "wsm-bt")) {
            if (skipped) skipped->push_back("wsm-bt (this QEMU was built without it)");
        } else if (!bt_ready) {
            if (skipped) skipped->push_back("wsm-bt (no Bluetooth link: wsmd could not create it)");
        } else {
            o += std::string(o.empty() ? "" : " ") + "-device wsm-bt,bus=xhci.0,name=" + vm_name + ",identity=" + s.bluetooth.identity +
                 (s.bluetooth.layout.empty() ? "" : ",layout=" + s.bluetooth.layout) +
                 (s.bluetooth.product.empty() ? "" : ",product=" + s.bluetooth.product);
        }
    }
    return o;
}

// Do the extra args QEMU was last configured with (vm.toml text) match? Used to decide whether to rewrite them.
inline bool args_match(const std::string& vm_toml, const std::string& args) {
    const bool has_bus = vm_toml.find("wsm-bus-pci") != std::string::npos, has_uvc = vm_toml.find("wsm-uvc") != std::string::npos;
    const bool want_bus = args.find("wsm-bus-pci") != std::string::npos, want_uvc = args.find("wsm-uvc") != std::string::npos;
    const bool has_bt = vm_toml.find("wsm-bt,") != std::string::npos, want_bt = args.find("wsm-bt,") != std::string::npos;
    if (has_bus != want_bus || has_uvc != want_uvc || has_bt != want_bt) return false;
    if (args.empty() || vm_toml.find(args) != std::string::npos) return true;
    // reims-ctl stores each argument as its own quoted string, so the joined text is never in vm.toml: check every argument.
    for (std::size_t i = 0; i < args.size();) {
        const std::size_t j = args.find(' ', i);
        const std::string tok = args.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (!tok.empty() && vm_toml.find(tok) == std::string::npos) return false;
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return true;
}

// USB "remember" choices as the settings API shows them (the manager keeps them in usb-choices.json).
inline std::string usb_remember_json(const std::map<std::string, usb::Choice>& m) {
    std::string o = "[";
    bool first = true;
    for (const auto& [k, c] : m) {
        if (c == usb::Choice::Ask) continue;
        o += std::string(first ? "" : ",") + "{\"device\":" + runtime::mj::quote(k) + ",\"choice\":" + runtime::mj::quote(usb::choice_name(c)) + "}";
        first = false;
    }
    return o + "]";
}

} // namespace wsm::devices
