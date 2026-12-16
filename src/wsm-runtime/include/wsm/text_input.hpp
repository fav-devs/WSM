#pragma once
// Text typed on Windows that is not a physical key press (SendInput KEYEVENTF_UNICODE / VK_PACKET,
// IME results, emoji, non-US layouts) turned into input for the macOS runtime. Pure functions, no OS
// dependencies, unit tested (wsm_text_input_tests).
//
// Two paths:
//  (a) US-layout characters become the QEMU qcode key events the streamer already sends (shift
//      handled), so they work without any guest helper.
//  (b) everything else is sent to wsm_winshot as "TYPE <base64 utf8>", which injects it with
//      CGEventKeyboardSetUnicodeString (needs the Accessibility permission in the guest).
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime::text {

struct KeyStroke { std::string qcode; bool shift = false; };

// Physical key (US layout) that types `c`, or false when none does (non-ASCII, control characters
// other than Enter and Tab). Caps Lock is not considered.
inline bool us_keystroke(char32_t c, KeyStroke& out) {
    out = {};
    if (c >= U'a' && c <= U'z') { out.qcode = std::string(1, static_cast<char>(c)); return true; }
    if (c >= U'A' && c <= U'Z') { out.qcode = std::string(1, static_cast<char>(c - U'A' + U'a')); out.shift = true; return true; }
    if (c >= U'0' && c <= U'9') { out.qcode = std::string(1, static_cast<char>(c)); return true; }
    static const char kShiftDigits[] = ")!@#$%^&*(";                    // Shift+0 .. Shift+9
    for (int i = 0; i < 10; ++i)
        if (c == static_cast<char32_t>(kShiftDigits[i])) { out.qcode = std::string(1, static_cast<char>('0' + i)); out.shift = true; return true; }
    struct P { char32_t plain, shifted; const char* q; };
    static const P kPunct[] = {
        {U'-', U'_', "minus"},          {U'=', U'+', "equal"},
        {U'[', U'{', "bracket_left"},   {U']', U'}', "bracket_right"},
        {U'\\', U'|', "backslash"},     {U';', U':', "semicolon"},
        {U'\'', U'"', "apostrophe"},    {U',', U'<', "comma"},
        {U'.', U'>', "dot"},            {U'/', U'?', "slash"},
        {U'`', U'~', "grave_accent"},
    };
    for (const P& p : kPunct) {
        if (c == p.plain) { out.qcode = p.q; return true; }
        if (c == p.shifted) { out.qcode = p.q; out.shift = true; return true; }
    }
    if (c == U' ') { out.qcode = "spc"; return true; }
    if (c == U'\n' || c == U'\r') { out.qcode = "ret"; return true; }
    if (c == U'\t') { out.qcode = "tab"; return true; }
    return false;
}

// The streamer's input events ("E{...}" strings) for one stroke: Shift down, key down, key up, Shift up.
inline std::vector<std::string> stroke_events(const KeyStroke& k) {
    auto ev = [](const std::string& q, bool down) {
        return std::string("E{\"type\":\"key\",\"data\":{\"down\":") + (down ? "true" : "false") +
               ",\"key\":{\"type\":\"qcode\",\"data\":\"" + q + "\"}}}";
    };
    std::vector<std::string> v;
    if (k.shift) v.push_back(ev("shift", true));
    v.push_back(ev(k.qcode, true));
    v.push_back(ev(k.qcode, false));
    if (k.shift) v.push_back(ev("shift", false));
    return v;
}

// Decodes UTF-8 into code points. Invalid bytes become U+FFFD.
inline std::u32string utf8_to_codepoints(const std::string& s) {
    std::u32string out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        int n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + static_cast<size_t>(n) > s.size()) { out.push_back(0xFFFD); ++i; continue; }
        char32_t c = n == 1 ? b : static_cast<char32_t>(b & (0xFF >> (n + 1)));
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            const unsigned char cb = static_cast<unsigned char>(s[i + static_cast<size_t>(k)]);
            if ((cb & 0xC0) != 0x80) { ok = false; break; }
            c = (c << 6) | (cb & 0x3F);
        }
        if (!ok) { out.push_back(0xFFFD); ++i; continue; }
        out.push_back(c);
        i += static_cast<size_t>(n);
    }
    return out;
}

inline std::string base64(const std::string& in) {
    static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8) | static_cast<uint8_t>(in[i + 2]);
        out += a[v >> 18]; out += a[(v >> 12) & 63]; out += a[(v >> 6) & 63]; out += a[v & 63];
    }
    if (i + 1 == in.size()) {
        const uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        out += a[v >> 18]; out += a[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == in.size()) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) | (static_cast<uint8_t>(in[i + 1]) << 8);
        out += a[v >> 18]; out += a[(v >> 12) & 63]; out += a[(v >> 6) & 63]; out += '=';
    }
    return out;
}

// How a text run should travel. All US-typeable -> `keys` (events in order); anything else -> the
// whole run goes through the guest helper so the order of characters is preserved.
struct Plan {
    bool all_keys = true;
    std::vector<std::string> events;   // valid when all_keys
};
inline Plan plan_text(const std::string& utf8) {
    Plan p;
    for (char32_t c : utf8_to_codepoints(utf8)) {
        KeyStroke k;
        if (!us_keystroke(c, k)) { p.all_keys = false; p.events.clear(); return p; }
        for (auto& e : stroke_events(k)) p.events.push_back(std::move(e));
    }
    return p;
}

} // namespace wsm::runtime::text
