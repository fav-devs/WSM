#pragma once
// hid.hpp - host side of WSM's virtual input devices (docs/virtual-devices.md, "Input"): HID report descriptors (parse,
// validate, synthesize), and the translation of Windows input (Raw Input keyboard and mouse, XInput gamepads) into
// HID input reports that the guest kext (WsmBusHIDDevice) hands to macOS as native HID devices.
// Pure C++20, no Windows API: Windows structures are mirrored by the small structs below (raw_input.cpp fills them).
// Unit-tested on Linux: tests/bus/wsm_input_tests.cpp.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "../../bus/wsm_bus_devices.h"

namespace wsm::devices::input {

// ===== report descriptor parsing =====================================================================================

struct DescriptorInfo {
    bool ok = false;
    std::string error;                    // first problem found, for logs and the Manager
    uint16_t usage_page = 0, usage = 0;   // of the first application collection (the device's primary usage)
    bool uses_report_ids = false;
    uint32_t max_input_bytes = 0;         // largest input report, including the report ID byte if any
    uint32_t max_output_bytes = 0;
    uint32_t max_feature_bytes = 0;       // feature reports are not bridged (the kext answers getReport unsupported)
    uint32_t applications = 0;
};

// Validates a HID 1.11 report descriptor against what macOS and the bridge accept: short items only, balanced
// collections, every main item inside an application collection, report IDs either everywhere or nowhere (and never 0),
// push/pop balanced, report size <= 32 bits, input reports within WSMBUS_HID_REPORT_MAX.
inline DescriptorInfo parse_report_descriptor(std::span<const uint8_t> d) {
    DescriptorInfo r;
    auto fail = [&](const char* why, size_t at) {
        r.ok = false;
        r.error = std::string(why) + " at byte " + std::to_string(at);
        return r;
    };
    if (d.empty()) return fail("empty descriptor", 0);
    if (d.size() > WSMBUS_HID_REPORT_DESC_MAX) return fail("descriptor too long", 0);
    struct Global {
        uint32_t usage_page = 0, report_size = 0, report_count = 0, report_id = 0;
    } g;
    std::vector<Global> stack;
    uint32_t last_usage = 0, last_usage_page_explicit = 0;
    bool usage_set = false;
    int depth = 0;
    bool saw_main_without_id = false;
    std::map<uint32_t, uint32_t> in_bits, out_bits, feat_bits;   // per report ID
    size_t i = 0;
    while (i < d.size()) {
        const size_t at = i;
        const uint8_t b = d[i++];
        if (b == 0xFE) return fail("long items are not supported", at);
        const uint32_t size = (b & 3u) == 3u ? 4u : (b & 3u);
        const uint8_t type = (b >> 2) & 3u, tag = b >> 4;
        if (i + size > d.size()) return fail("item runs past the end", at);
        uint32_t u = 0;
        for (uint32_t k = 0; k < size; k++) u |= uint32_t(d[i + k]) << (8 * k);
        i += size;
        if (type == 0) {   // main
            if (tag == 0x8 || tag == 0x9 || tag == 0xB) {
                if (depth == 0) return fail("input/output/feature outside a collection", at);
                if (r.uses_report_ids && g.report_id == 0) return fail("report without an ID in a descriptor that uses IDs", at);
                if (g.report_id == 0) saw_main_without_id = true;
                if (g.report_size == 0 && g.report_count != 0) return fail("report size 0", at);
                const uint32_t bits = g.report_size * g.report_count;
                auto& m = tag == 0x8 ? in_bits : tag == 0x9 ? out_bits : feat_bits;
                m[g.report_id] += bits;
            } else if (tag == 0xA) {   // collection
                if (depth == 0 && u == 1) {   // application
                    r.applications++;
                    if (r.applications == 1) {
                        if (!usage_set) return fail("application collection without a usage", at);
                        r.usage_page = static_cast<uint16_t>(last_usage_page_explicit ? last_usage_page_explicit : g.usage_page);
                        r.usage = static_cast<uint16_t>(last_usage);
                    }
                } else if (depth == 0) {
                    return fail("top-level collection is not an application collection", at);
                }
                if (++depth > 16) return fail("collections nested too deep", at);
            } else if (tag == 0xC) {   // end collection
                if (depth == 0) return fail("end collection without collection", at);
                depth--;
            } else {
                return fail("unknown main item", at);
            }
            usage_set = false;   // local items end with each main item
            last_usage_page_explicit = 0;
        } else if (type == 1) {   // global
            switch (tag) {
            case 0x0: g.usage_page = u; break;
            case 0x7:
                if (u > 32) return fail("report size over 32 bits", at);
                g.report_size = u;
                break;
            case 0x8:
                if (u == 0 || u > 255) return fail("report ID must be 1..255", at);
                if (saw_main_without_id) return fail("report ID after reports without one", at);
                r.uses_report_ids = true;
                g.report_id = u;
                break;
            case 0x9:
                if (u > 4096) return fail("report count too large", at);
                g.report_count = u;
                break;
            case 0xA:
                if (stack.size() >= 8) return fail("push stack overflow", at);
                stack.push_back(g);
                break;
            case 0xB:
                if (stack.empty()) return fail("pop without push", at);
                g = stack.back();
                stack.pop_back();
                break;
            case 0x1: case 0x2: case 0x3: case 0x4: case 0x5: case 0x6: break;   // logical/physical/unit: not needed
            default: return fail("unknown global item", at);
            }
        } else if (type == 2) {   // local
            if (tag == 0x0 && !usage_set) {
                usage_set = true;
                if (size == 4) {   // extended usage: page in the high half
                    last_usage_page_explicit = u >> 16;
                    last_usage = u & 0xFFFFu;
                } else {
                    last_usage = u;
                }
            } else if (tag == 0x1 && !usage_set) {   // usage minimum counts as a usage
                usage_set = true;
                last_usage = u & 0xFFFFu;
            }
        } else {
            return fail("reserved item type", at);
        }
    }
    if (depth != 0) return fail("collection not closed", d.size());
    if (!stack.empty()) return fail("push without pop", d.size());
    if (r.applications == 0) return fail("no application collection", d.size());
    auto max_bytes = [&](const std::map<uint32_t, uint32_t>& m) {
        uint32_t best = 0;
        for (const auto& [id, bits] : m) best = std::max(best, (bits + 7) / 8 + (r.uses_report_ids ? 1u : 0u));
        return best;
    };
    r.max_input_bytes = max_bytes(in_bits);
    r.max_output_bytes = max_bytes(out_bits);
    r.max_feature_bytes = max_bytes(feat_bits);
    if (r.max_input_bytes == 0) return fail("no input report", d.size());
    if (r.max_input_bytes > WSMBUS_HID_REPORT_MAX) return fail("input report larger than the bridge carries (64 bytes)", d.size());
    if (r.max_output_bytes > WSMBUS_HID_REPORT_MAX) return fail("output report larger than the bridge carries (64 bytes)", d.size());
    r.ok = true;
    return r;
}

// ===== synthesized devices ===========================================================================================
// WSM's own descriptors: what the Mac sees for a Windows keyboard, mouse or XInput pad. Fixed layouts keep the
// translation simple and testable; the vendor/product IDs announced are the Windows device's own when known.

inline const std::vector<uint8_t>& keyboard_descriptor() {
    static const std::vector<uint8_t> d = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,                     // Generic Desktop, Keyboard, Application
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,   // modifiers
        0x95, 0x01, 0x75, 0x08, 0x81, 0x01,                     // reserved byte
        0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x95, 0x05, 0x75, 0x01, 0x91, 0x02,   // LEDs (output)
        0x95, 0x01, 0x75, 0x03, 0x91, 0x01,                     // LED padding
        0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x95, 0x06, 0x75, 0x08, 0x81, 0x00,   // 6 keys
        0xC0,
    };
    return d;
}
constexpr uint32_t kKeyboardReport = 8;

inline const std::vector<uint8_t>& mouse_descriptor() {
    static const std::vector<uint8_t> d = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00,   // Mouse, Application, Pointer, Physical
        0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01, 0x95, 0x05, 0x75, 0x01, 0x81, 0x02,   // 5 buttons
        0x95, 0x01, 0x75, 0x03, 0x81, 0x01,                               // padding
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x06,   // X, Y rel 16
        0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,                                       // wheel
        0x05, 0x0C, 0x0A, 0x38, 0x02, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,                     // AC Pan
        0xC0, 0xC0,
    };
    return d;
}
constexpr uint32_t kMouseReport = 7;

inline const std::vector<uint8_t>& gamepad_descriptor() {
    static const std::vector<uint8_t> d = {
        0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,                                                   // Game Pad, Application
        0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x10, 0x81, 0x02,   // 16 buttons
        0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,         // hat 0..7, degrees
        0x75, 0x04, 0x95, 0x01, 0x81, 0x42,                                                               // null state
        0x65, 0x00, 0x45, 0x00, 0x75, 0x04, 0x95, 0x01, 0x81, 0x01,                                       // padding
        0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x04, 0x81, 0x02,  // sticks
        0x09, 0x32, 0x09, 0x35, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,         // triggers Z, Rz
        0x06, 0x00, 0xFF, 0x09, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x91, 0x02,   // rumble (output)
        0xC0,
    };
    return d;
}
constexpr uint32_t kGamepadReport = 13;

// DEV_ANNOUNCE descriptor for a HID channel: wsmbus_hid_desc + report descriptor. Empty if the descriptor is invalid.
inline std::vector<uint8_t> make_hid_announce(uint32_t kind, uint16_t vid, uint16_t pid, std::span<const uint8_t> rd,
                                              std::string* error = nullptr, uint32_t country = 0) {
    DescriptorInfo info = parse_report_descriptor(rd);
    if (!info.ok) {
        if (error) *error = info.error;
        return {};
    }
    wsmbus_hid_desc h{};
    h.version = 1;
    h.kind = kind;
    h.vendor_id = vid;
    h.product_id = pid;
    h.version_number = 0x0100;
    h.country_code = country;
    h.primary_usage_page = info.usage_page;
    h.primary_usage = info.usage;
    h.max_input_report = info.max_input_bytes;
    h.report_desc_len = static_cast<uint32_t>(rd.size());
    std::vector<uint8_t> out(sizeof(h) + rd.size());
    std::memcpy(out.data(), &h, sizeof(h));
    std::memcpy(out.data() + sizeof(h), rd.data(), rd.size());
    return out;
}

// ===== keyboard: Raw Input scancodes -> boot keyboard reports ========================================================

// Mirrors RAWKEYBOARD (MakeCode, Flags): RI_KEY_BREAK 1, RI_KEY_E0 2, RI_KEY_E1 4.
struct RawKey {
    uint16_t make_code = 0;
    uint16_t flags = 0;
};
constexpr uint16_t kRiKeyBreak = 1, kRiKeyE0 = 2, kRiKeyE1 = 4;

// Scan code set 1 (what Windows reports) to HID usage page 7. 0 = not mapped (media keys live on the consumer page
// and are not bridged; the Mac's own keys for them are unaffected).
inline uint8_t usage_for_scancode(uint16_t code, bool e0) {
    static const std::array<uint8_t, 0x80> plain = [] {
        std::array<uint8_t, 0x80> t{};
        const uint8_t row[] = {0, 0x29, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E, 0x2A, 0x2B,   // 00-0F
                               0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30, 0x28, 0xE0, 0x04, 0x16,   // 10-1F
                               0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x35, 0xE1, 0x31, 0x1D, 0x1B, 0x06, 0x19,   // 20-2F
                               0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xE5, 0x55, 0xE2, 0x2C, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E,   // 30-3F
                               0x3F, 0x40, 0x41, 0x42, 0x43, 0x53, 0x47, 0x5F, 0x60, 0x61, 0x56, 0x5C, 0x5D, 0x5E, 0x57, 0x59,   // 40-4F
                               0x5A, 0x5B, 0x62, 0x63, 0x46, 0, 0x64, 0x44, 0x45, 0x67};                                            // 50-59
        for (size_t i = 0; i < sizeof(row); i++) t[i] = row[i];
        const uint8_t f13[] = {0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x6F, 0x70, 0x71, 0x72};   // 64-6E: F13-F23
        for (size_t i = 0; i < sizeof(f13); i++) t[0x64 + i] = f13[i];
        t[0x76] = 0x73;   // F24
        t[0x70] = 0x88;   // Katakana/Hiragana (International2)
        t[0x73] = 0x87;   // Ro (International1)
        t[0x79] = 0x8A;   // Henkan (International4)
        t[0x7B] = 0x8B;   // Muhenkan (International5)
        t[0x7D] = 0x89;   // Yen (International3)
        t[0x7E] = 0x85;   // Keypad comma (Brazil)
        return t;
    }();
    if (code >= 0x80) return 0;
    if (!e0) return plain[code];
    switch (code) {
    case 0x1C: return 0x58;   // keypad Enter
    case 0x1D: return 0xE4;   // right Ctrl
    case 0x35: return 0x54;   // keypad /
    case 0x37: return 0x46;   // Print Screen
    case 0x38: return 0xE6;   // right Alt (AltGr)
    case 0x46: return 0x48;   // Ctrl+Break -> Pause
    case 0x47: return 0x4A;   // Home
    case 0x48: return 0x52;   // Up
    case 0x49: return 0x4B;   // Page Up
    case 0x4B: return 0x50;   // Left
    case 0x4D: return 0x4F;   // Right
    case 0x4F: return 0x4D;   // End
    case 0x50: return 0x51;   // Down
    case 0x51: return 0x4E;   // Page Down
    case 0x52: return 0x49;   // Insert
    case 0x53: return 0x4C;   // Delete
    case 0x5B: return 0xE3;   // left Windows -> left GUI (Command on the Mac)
    case 0x5C: return 0xE7;   // right Windows -> right GUI
    case 0x5D: return 0x65;   // Application (menu)
    case 0x5E: return 0x66;   // Power
    default: return 0;        // includes E0 2A / E0 AA, the fake shifts around some keys
    }
}

class KeyboardTranslator {
public:
    // Feeds one Raw Input key event. Returns the new 8-byte report if the state changed.
    std::optional<std::array<uint8_t, kKeyboardReport>> key(const RawKey& k) {
        const bool up = k.flags & kRiKeyBreak;
        uint8_t usage;
        if (k.flags & kRiKeyE1) {   // Pause: E1 1D (+ 45). Windows sends 1D with E1, then 45 without prefix.
            if (k.make_code != 0x1D) return std::nullopt;
            usage = 0x48;
            swallow_45_ = true;
        } else if (swallow_45_ && k.make_code == 0x45 && !(k.flags & kRiKeyE0)) {
            swallow_45_ = up ? false : swallow_45_;   // the 45 that completes Pause, not Num Lock
            return std::nullopt;
        } else {
            usage = usage_for_scancode(k.make_code, k.flags & kRiKeyE0);
        }
        if (!usage) return std::nullopt;
        bool changed;
        if (usage >= 0xE0 && usage <= 0xE7) {
            uint8_t bit = uint8_t(1u << (usage - 0xE0));
            uint8_t before = mods_;
            mods_ = up ? uint8_t(mods_ & ~bit) : uint8_t(mods_ | bit);
            changed = before != mods_;
        } else {
            auto it = std::find(keys_.begin(), keys_.end(), usage);
            if (up) {
                changed = it != keys_.end();
                if (changed) keys_.erase(it);
            } else {
                changed = it == keys_.end();   // auto-repeat of a held key: no new report
                if (changed) keys_.push_back(usage);
            }
        }
        if (!changed) return std::nullopt;
        return report();
    }
    // All keys up (focus left the VM, device removed): avoids a key stuck down on the Mac.
    std::array<uint8_t, kKeyboardReport> release_all() {
        keys_.clear();
        mods_ = 0;
        swallow_45_ = false;
        return report();
    }
    std::array<uint8_t, kKeyboardReport> report() const {
        std::array<uint8_t, kKeyboardReport> r{};
        r[0] = mods_;
        if (keys_.size() > 6) {
            std::fill(r.begin() + 2, r.end(), uint8_t{0x01});   // ErrorRollOver: more than 6 keys held
        } else {
            for (size_t i = 0; i < keys_.size(); i++) r[2 + i] = keys_[i];
        }
        return r;
    }

private:
    uint8_t mods_ = 0;
    std::vector<uint8_t> keys_;   // held, in press order
    bool swallow_45_ = false;
};

// ===== mouse: Raw Input -> relative mouse reports ====================================================================

// Mirrors RAWMOUSE: usFlags, usButtonFlags, usButtonData (wheel), lLastX/lLastY.
struct RawMouse {
    uint16_t flags = 0;          // MOUSE_MOVE_ABSOLUTE 1, MOUSE_VIRTUAL_DESKTOP 2
    uint16_t button_flags = 0;   // RI_MOUSE_*
    int16_t button_data = 0;     // wheel delta, 120 per notch
    int32_t dx = 0, dy = 0;
};
constexpr uint16_t kRiMouseWheel = 0x400, kRiMouseHWheel = 0x800, kMouseMoveAbsolute = 1;

class MouseTranslator {
public:
    // Returns the reports for one event (motion beyond +-32767 is split over several reports; usually one).
    std::vector<std::array<uint8_t, kMouseReport>> event(const RawMouse& m) {
        for (int b = 0; b < 5; b++) {
            if (m.button_flags & (1u << (2 * b))) buttons_ |= uint8_t(1u << b);
            if (m.button_flags & (2u << (2 * b))) buttons_ &= uint8_t(~(1u << b));
        }
        int32_t wheel = 0, pan = 0;
        if (m.button_flags & kRiMouseWheel) wheel = notches(wheel_rest_, m.button_data);
        if (m.button_flags & kRiMouseHWheel) pan = notches(pan_rest_, m.button_data);
        // Absolute motion (pen tablets, remote desktop) has no meaning for a relative mouse: buttons and wheel only.
        int64_t dx = (m.flags & kMouseMoveAbsolute) ? 0 : m.dx, dy = (m.flags & kMouseMoveAbsolute) ? 0 : m.dy;
        std::vector<std::array<uint8_t, kMouseReport>> out;
        do {
            int32_t sx = static_cast<int32_t>(std::clamp<int64_t>(dx, -32767, 32767));
            int32_t sy = static_cast<int32_t>(std::clamp<int64_t>(dy, -32767, 32767));
            int32_t sw = std::clamp(wheel, -127, 127), sp = std::clamp(pan, -127, 127);
            dx -= sx, dy -= sy, wheel -= sw, pan -= sp;
            std::array<uint8_t, kMouseReport> r{};
            r[0] = buttons_;
            r[1] = uint8_t(sx & 0xFF), r[2] = uint8_t((sx >> 8) & 0xFF);
            r[3] = uint8_t(sy & 0xFF), r[4] = uint8_t((sy >> 8) & 0xFF);
            r[5] = uint8_t(int8_t(sw));
            r[6] = uint8_t(int8_t(sp));    // Windows tilt: positive = right, as HID AC Pan (checked in the first-run plan)
            out.push_back(r);
        } while (dx || dy || wheel || pan);
        return out;
    }
    std::array<uint8_t, kMouseReport> release_all() {
        buttons_ = 0;
        wheel_rest_ = pan_rest_ = 0;
        return std::array<uint8_t, kMouseReport>{};
    }
    uint8_t buttons() const { return buttons_; }

private:
    // High-resolution wheels send fractions of a notch (e.g. 30): accumulate, emit whole notches.
    static int32_t notches(int32_t& rest, int16_t data) {
        rest += data;
        int32_t n = rest / 120;
        rest -= n * 120;
        return n;
    }
    uint8_t buttons_ = 0;
    int32_t wheel_rest_ = 0, pan_rest_ = 0;
};

// ===== gamepad: XInput state -> gamepad report; rumble back =========================================================

// Mirrors XINPUT_GAMEPAD.
struct XPad {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0, right_trigger = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
namespace xbtn {
constexpr uint16_t Up = 0x0001, Down = 0x0002, Left = 0x0004, Right = 0x0008, Start = 0x0010, Back = 0x0020,
                   LThumb = 0x0040, RThumb = 0x0080, LB = 0x0100, RB = 0x0200, Guide = 0x0400, A = 0x1000, B = 0x2000,
                   X = 0x4000, Y = 0x8000;
}

inline std::array<uint8_t, kGamepadReport> gamepad_report(const XPad& p) {
    // Buttons 1..11: A B X Y LB RB Back Start LS RS Guide (the usual HID order SDL and games expect).
    static constexpr uint16_t order[] = {xbtn::A, xbtn::B, xbtn::X, xbtn::Y, xbtn::LB, xbtn::RB, xbtn::Back, xbtn::Start,
                                         xbtn::LThumb, xbtn::RThumb, xbtn::Guide};
    uint16_t b = 0;
    for (size_t i = 0; i < std::size(order); i++)
        if (p.buttons & order[i]) b |= uint16_t(1u << i);
    // Hat: 0 = up, clockwise, 8 = centred. Opposite directions held together cancel.
    int v = ((p.buttons & xbtn::Up) ? -1 : 0) + ((p.buttons & xbtn::Down) ? 1 : 0);
    int h = ((p.buttons & xbtn::Left) ? -1 : 0) + ((p.buttons & xbtn::Right) ? 1 : 0);
    static constexpr uint8_t hat_of[3][3] = {{7, 0, 1}, {6, 8, 2}, {5, 4, 3}};   // [v+1][h+1]
    uint8_t hat = hat_of[v + 1][h + 1];
    auto axis = [](int32_t x) { return static_cast<int16_t>(std::clamp(x, -32767, 32767)); };
    // HID Y grows downwards, XInput Y upwards.
    const int16_t ax[4] = {axis(p.lx), axis(-int32_t(p.ly)), axis(p.rx), axis(-int32_t(p.ry))};
    std::array<uint8_t, kGamepadReport> r{};
    r[0] = uint8_t(b & 0xFF), r[1] = uint8_t(b >> 8);
    r[2] = hat;
    for (int i = 0; i < 4; i++) {
        r[3 + 2 * i] = uint8_t(uint16_t(ax[i]) & 0xFF);
        r[4 + 2 * i] = uint8_t(uint16_t(ax[i]) >> 8);
    }
    r[11] = p.left_trigger;
    r[12] = p.right_trigger;
    return r;
}

// Output report from the Mac (2 bytes: left/heavy motor, right/light motor, 0..255) -> XINPUT_VIBRATION speeds.
struct Rumble {
    uint16_t left = 0, right = 0;
};
inline std::optional<Rumble> rumble_from_output(std::span<const uint8_t> report) {
    if (report.size() < 2) return std::nullopt;
    return Rumble{uint16_t(report[0] * 257u), uint16_t(report[1] * 257u)};
}

// ===== device identity ===============================================================================================

// VID/PID from a Raw Input / SetupAPI device path, e.g. \\?\HID#VID_046D&PID_C52B&MI_00#7&2a3b&0&0000#{...}.
// Returns false for paths without both (ACPI\PNP0303 PS/2 keyboards, RDP virtual devices).
inline bool parse_vid_pid(const std::string& path, uint16_t& vid, uint16_t& pid) {
    std::string up(path);
    std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    auto hex4 = [&](const char* key, uint16_t& out) {
        size_t at = up.find(key);
        if (at == std::string::npos || at + std::strlen(key) + 4 > up.size()) return false;
        uint32_t v = 0;
        for (size_t k = at + std::strlen(key); k < at + std::strlen(key) + 4; k++) {
            char c = up[k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + uint32_t(d);
        }
        out = static_cast<uint16_t>(v);
        return true;
    };
    uint16_t v = 0, p = 0;
    if (!hex4("VID_", v) || !hex4("PID_", p)) return false;
    vid = v, pid = p;
    return true;
}

} // namespace wsm::devices::input
