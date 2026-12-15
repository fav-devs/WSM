#pragma once
// policy.hpp - which Windows input devices are shared with the Mac as native HID devices, and when
// (docs/virtual-devices.md, "Input"; configured by the Wsmfile [devices] input rules and the Manager's Devices page).
// Pure C++20, unit-tested on Linux.
//
// Sharing, not stealing: Windows keeps every device. A shared device's input goes to BOTH systems, so the default is
// to forward only while the VM window has focus, and keyboards/mice are off by default: the VM window already sends
// them to the Mac through QEMU's own input path, and enabling both would type twice. Turning a keyboard or mouse on is
// for a second device dedicated to the Mac (a gaming mouse whose buttons/rate the Mac should see natively, a keyboard
// with a Mac layout), used with "always" while Windows ignores it. Hiding a device's input from Windows needs a
// filter driver, which WSM does not ship.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../../bus/wsm_bus_devices.h"

namespace wsm::devices::input {

enum class Kind { Keyboard, Mouse, Gamepad };
enum class Forward { Never, Focused, Always };

struct InputDevice {
    Kind kind = Kind::Gamepad;
    uint16_t vid = 0, pid = 0;   // 0 when unknown (PS/2, XInput slot without a HID path)
    int xinput_slot = -1;        // 0..3 for XInput pads
    std::string path;            // Raw Input device path (stable while plugged into the same port)
    std::string name;
};

// A rule from the config. `match` is one of: "keyboard" | "mouse" | "gamepad" | "*" | "vvvv:pppp" (hex VID:PID) |
// "xinput:N" | "path:<substring of the device path>". The first matching rule decides; no match -> the defaults.
struct InputRule {
    std::string match;
    Forward forward = Forward::Focused;
};

inline const char* kind_name(Kind k) { return k == Kind::Keyboard ? "keyboard" : k == Kind::Mouse ? "mouse" : "gamepad"; }

inline uint32_t hid_kind(Kind k) {
    return k == Kind::Keyboard ? WSMBUS_HID_KIND_KEYBOARD : k == Kind::Mouse ? WSMBUS_HID_KIND_MOUSE : WSMBUS_HID_KIND_GAMEPAD;
}

inline const char* forward_name(Forward f) { return f == Forward::Never ? "off" : f == Forward::Focused ? "focused" : "always"; }

// Parses "off" | "focused" | "always" (the config's spelling). Returns false for anything else.
inline bool parse_forward(const std::string& s, Forward& out) {
    if (s == "off") out = Forward::Never;
    else if (s == "focused") out = Forward::Focused;
    else if (s == "always") out = Forward::Always;
    else return false;
    return true;
}

inline std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Is `match` a rule the policy understands? (The config loader reports the others instead of silently ignoring them.)
inline bool valid_match(const std::string& m0) {
    std::string m = lower(m0);
    if (m == "keyboard" || m == "mouse" || m == "gamepad" || m == "*") return true;
    if (m.rfind("xinput:", 0) == 0) return m.size() == 8 && m[7] >= '0' && m[7] <= '3';
    if (m.rfind("path:", 0) == 0) return m.size() > 5;
    if (m.size() == 9 && m[4] == ':') {
        for (size_t i = 0; i < 9; i++)
            if (i != 4 && !std::isxdigit(static_cast<unsigned char>(m[i]))) return false;
        return true;
    }
    return false;
}

inline bool rule_matches(const InputRule& r, const InputDevice& d) {
    std::string m = lower(r.match);
    if (m == "*") return true;
    if (m == kind_name(d.kind)) return true;
    if (m.rfind("xinput:", 0) == 0) return d.xinput_slot >= 0 && m.size() == 8 && m[7] - '0' == d.xinput_slot;
    if (m.rfind("path:", 0) == 0) return !d.path.empty() && lower(d.path).find(m.substr(5)) != std::string::npos;
    if (m.size() == 9 && m[4] == ':' && valid_match(m)) {
        if (!d.vid && !d.pid) return false;
        return std::stoul(m.substr(0, 4), nullptr, 16) == d.vid && std::stoul(m.substr(5), nullptr, 16) == d.pid;
    }
    return false;
}

inline Forward default_forward(Kind k) { return k == Kind::Gamepad ? Forward::Focused : Forward::Never; }

inline Forward decide(const InputDevice& d, const std::vector<InputRule>& rules) {
    for (const auto& r : rules)
        if (rule_matches(r, d)) return r.forward;
    return default_forward(d.kind);
}

inline bool forward_now(Forward f, bool vm_focused) { return f == Forward::Always || (f == Forward::Focused && vm_focused); }

// Stable key for remembering a device in the Manager (same model in the same port -> same key).
inline std::string device_key(const InputDevice& d) {
    char b[16];
    if (d.xinput_slot >= 0) return "xinput:" + std::to_string(d.xinput_slot);
    if (d.vid || d.pid) {
        std::snprintf(b, sizeof(b), "%04x:%04x", d.vid, d.pid);
        return b;
    }
    return "path:" + lower(d.path);
}

} // namespace wsm::devices::input
