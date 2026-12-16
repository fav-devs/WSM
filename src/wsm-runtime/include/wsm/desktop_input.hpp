#pragma once
// Desktop mode input translation into the QEMU input events the streamer already queues
// ("E{...}" / "M{...}" / "W..." strings, see window_streamer.cpp and input_batches.hpp).
// Pure, unit tested (wsm_desktop_tests).
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace wsm::runtime::desktop {

// How Windows modifier keys become macOS ones.
enum class ModifierMode {
    Windows,   // Ctrl -> Command, Win -> Control, Alt -> Option: Ctrl+C/V/S/Z behave as on Windows (default)
    Mac,       // physical layout of a Mac keyboard: Ctrl -> Control, Win -> Command, Alt -> Option
};
inline bool parse_modifier_mode(const std::string& s, ModifierMode& out) {
    if (s == "windows") out = ModifierMode::Windows;
    else if (s == "mac") out = ModifierMode::Mac;
    else return false;
    return true;
}

// Windows virtual-key codes used here (kept numeric so this header needs no <windows.h>).
constexpr uint32_t kVkShift = 0x10, kVkControl = 0x11, kVkMenu = 0x12, kVkLWin = 0x5B, kVkRWin = 0x5C,
                   kVkLShift = 0xA0, kVkRShift = 0xA1, kVkLControl = 0xA2, kVkRControl = 0xA3,
                   kVkLMenu = 0xA4, kVkRMenu = 0xA5, kVkCapital = 0x14;

// QEMU qcode for a modifier key, or empty when `vk` is not a modifier. Non-modifier keys go through
// the streamer's regular vk_to_qcode.
inline std::string modifier_qcode(uint32_t vk, ModifierMode mode) {
    switch (vk) {
        case kVkShift: case kVkLShift: return "shift";
        case kVkRShift: return "shift_r";
        case kVkMenu: case kVkLMenu: return "alt";
        case kVkRMenu: return "alt_r";
        case kVkControl: case kVkLControl: return mode == ModifierMode::Windows ? "meta_l" : "ctrl";
        case kVkRControl: return mode == ModifierMode::Windows ? "meta_r" : "ctrl_r";
        case kVkLWin: return mode == ModifierMode::Windows ? "ctrl" : "meta_l";
        case kVkRWin: return mode == ModifierMode::Windows ? "ctrl_r" : "meta_r";
        default: return {};
    }
}

inline std::string key_event(const std::string& qcode, bool down) {
    return std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (down ? "true" : "false") +
           ",\"key\":{\"type\":\"qcode\",\"data\":\"" + qcode + "\"}}}";
}

// Pointer position: QEMU absolute axes. Queued as an 'M' item (the input thread coalesces moves).
inline std::string abs_event(int ax, int ay) {
    return "M{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":" + std::to_string(ax) +
           "}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":" + std::to_string(ay) + "}}";
}

// Mouse buttons: 0 left, 1 right, 2 middle, 3 back (X1 -> "side"), 4 forward (X2 -> "extra").
inline const char* button_name(int button) {
    switch (button) {
        case 0: return "left"; case 1: return "right"; case 2: return "middle";
        case 3: return "side"; case 4: return "extra"; default: return nullptr;
    }
}
inline std::string button_event(int button, bool down) {
    const char* n = button_name(button);
    if (!n) return {};
    return std::string("E{\"type\":\"btn\",\"data\":{\"down\":") + (down ? "true" : "false") + ",\"button\":\"" + n + "\"}}";
}

// Wheel: accumulates fractional notches (precision touchpads) and emits whole notches.
struct WheelAccumulator {
    float v = 0, h = 0;
    // Positive dy = scroll up (away from the user), positive dx = scroll right, in notches.
    // Returns the queue items: vertical as one 'W' item (merged by the input thread), horizontal as 'E' items.
    std::vector<std::string> add(float dy, float dx) {
        std::vector<std::string> out;
        v += dy; h += dx;
        const int vs = static_cast<int>(v), hs = static_cast<int>(h);
        v -= vs; h -= hs;
        if (vs != 0) {
            const char* b = vs > 0 ? "wheel-up" : "wheel-down";
            std::string ev = "W";
            for (int i = 0; i < std::abs(vs); ++i) {
                if (i) ev += ',';
                ev += std::string("{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") + b +
                      "\"}},{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + b + "\"}}";
            }
            out.push_back(ev);
        }
        for (int i = 0; i < std::abs(hs); ++i) {
            const char* b = hs > 0 ? "wheel-right" : "wheel-left";
            out.push_back(std::string("E{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\"") + b + "\"}},{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\"" + b + "\"}}");
        }
        return out;
    }
};

// A hotkey such as "Ctrl+Alt+M". mods: 1 Alt, 2 Ctrl, 4 Shift, 8 Win (the Win32 MOD_* values).
struct Hotkey { uint32_t mods = 0; uint32_t vk = 0; bool valid = false; };
inline Hotkey parse_hotkey(const std::string& text) {
    Hotkey hk;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t plus = text.find('+', pos);
        std::string tok = text.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        for (char& c : tok) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (tok == "ctrl" || tok == "control") hk.mods |= 2;
        else if (tok == "alt") hk.mods |= 1;
        else if (tok == "shift") hk.mods |= 4;
        else if (tok == "win") hk.mods |= 8;
        else if (tok.size() == 1 && std::isalnum(static_cast<unsigned char>(tok[0]))) hk.vk = static_cast<uint32_t>(std::toupper(static_cast<unsigned char>(tok[0])));
        else if (tok.size() >= 2 && tok[0] == 'f' && std::isdigit(static_cast<unsigned char>(tok[1]))) {
            const int n = std::atoi(tok.c_str() + 1);
            if (n >= 1 && n <= 24) hk.vk = 0x6F + static_cast<uint32_t>(n);
            else return {};
        } else return {};
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    hk.valid = hk.vk != 0 && hk.mods != 0;     // a bare key would steal normal typing
    return hk;
}

} // namespace wsm::runtime::desktop
