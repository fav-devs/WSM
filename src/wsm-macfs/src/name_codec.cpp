#include "wsm/macfs/name_codec.hpp"

namespace wsm::macfs {

bool utf8_to_utf16(std::string_view in, std::u16string& out) {
    out.clear();
    out.reserve(in.size());
    const auto* p = reinterpret_cast<const unsigned char*>(in.data());
    const size_t n = in.size();
    for (size_t i = 0; i < n;) {
        uint32_t c = p[i], cp = 0;
        size_t len = 0;
        if (c == 0) return false;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
        i += len;
    }
    return true;
}

bool utf16_to_utf8(std::u16string_view in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        uint32_t c = in[i];
        if (c == 0) return false;
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 >= in.size() || in[i + 1] < 0xDC00 || in[i + 1] > 0xDFFF) return false;
            c = 0x10000 + ((c - 0xD800) << 10) + (in[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            return false;
        }
        if (c < 0x80) out.push_back(static_cast<char>(c));
        else if (c < 0x800) { out.push_back(static_cast<char>(0xC0 | (c >> 6))); out.push_back(static_cast<char>(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return true;
}

static char16_t lower_ascii(char16_t c) { return (c >= u'A' && c <= u'Z') ? static_cast<char16_t>(c + 32) : c; }

bool is_reserved_device_name(std::u16string_view name) {
    size_t dot = name.find(u'.');
    std::u16string stem(name.substr(0, dot));
    while (!stem.empty() && (stem.back() == u' ')) stem.pop_back();
    for (auto& c : stem) c = lower_ascii(c);
    if (stem == u"con" || stem == u"prn" || stem == u"aux" || stem == u"nul" || stem == u"conin$" || stem == u"conout$") return true;
    if (stem.size() == 4 && (stem.compare(0, 3, u"com") == 0 || stem.compare(0, 3, u"lpt") == 0) && stem[3] >= u'1' && stem[3] <= u'9') return true;
    return false;
}

static void put_escape(std::u16string& out, char16_t c) {
    static const char16_t hex[] = u"0123456789ABCDEF";
    out += kEscape;
    out += hex[(c >> 4) & 15];
    out += hex[c & 15];
}

std::u16string escape_component(std::u16string_view name) {
    std::u16string out;
    out.reserve(name.size() + 4);
    for (char16_t c : name) {
        const bool bad = c < 0x20 || c == u'<' || c == u'>' || c == u':' || c == u'"' || c == u'|' || c == u'?' ||
                         c == u'*' || c == u'\\' || c == u'/' || c == 0x7F;
        if (c == kEscape) { out += kEscape; out += kEscape; }
        else if (bad) put_escape(out, c);
        else out += c;
    }
    if (!out.empty() && (out.back() == u'.' || out.back() == u' ')) {
        // escape the trailing dots/spaces one by one from the end ("a.." -> "a.％2E" is still illegal: "a％2E％2E")
        size_t k = out.size();
        while (k > 0 && (out[k - 1] == u'.' || out[k - 1] == u' ')) --k;
        std::u16string tail(out.substr(k));
        out.resize(k);
        for (char16_t c : tail) put_escape(out, c);
    }
    if (!out.empty() && is_reserved_device_name(out)) {
        char16_t first = out[0];
        std::u16string head;
        put_escape(head, first);
        out = head + out.substr(1);
    }
    return out;
}

bool unescape_component(std::u16string_view in, std::u16string& out) {
    out.clear();
    auto hexv = [](char16_t c) -> int {
        return c >= u'0' && c <= u'9' ? c - u'0' : c >= u'A' && c <= u'F' ? c - u'A' + 10 : c >= u'a' && c <= u'f' ? c - u'a' + 10 : -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != kEscape) { out += in[i]; continue; }
        if (i + 1 < in.size() && in[i + 1] == kEscape) { out += kEscape; ++i; continue; }
        if (i + 2 >= in.size()) return false;
        int h = hexv(in[i + 1]), l = hexv(in[i + 2]);
        if (h < 0 || l < 0) return false;
        char16_t c = static_cast<char16_t>(h * 16 + l);
        if (c >= 0x80 || c == 0) return false;
        out += c;
        i += 2;
    }
    return true;
}

std::optional<std::u16string> mac_to_windows(std::string_view mac_name) {
    std::u16string w;
    if (mac_name.empty() || !utf8_to_utf16(mac_name, w)) return std::nullopt;
    return escape_component(w);
}

std::optional<std::string> windows_to_mac(std::u16string_view win_name) {
    std::u16string raw;
    std::string out;
    if (win_name.empty() || !unescape_component(win_name, raw) || !utf16_to_utf8(raw, out)) return std::nullopt;
    // Only the canonical spelling is accepted, so two Windows names can never mean the same Mac name ("a.b" vs "a％2Eb").
    if (escape_component(raw) != win_name) return std::nullopt;
    if (out.empty() || out == "." || out == ".." || out.find('/') != std::string::npos || out.size() > 255) return std::nullopt;
    return out;
}

std::optional<std::string> windows_path_to_mac(std::u16string_view p) {
    std::string out;
    size_t i = 0;
    while (i < p.size()) {
        while (i < p.size() && (p[i] == u'\\' || p[i] == u'/')) ++i;
        if (i >= p.size()) break;
        size_t j = i;
        while (j < p.size() && p[j] != u'\\' && p[j] != u'/') ++j;
        auto name = windows_to_mac(p.substr(i, j - i));
        if (!name) return std::nullopt;
        if (!out.empty()) out += '/';
        out += *name;
        i = j;
    }
    return out;
}

std::optional<std::u16string> mac_path_to_windows(std::string_view p) {
    std::u16string out;
    size_t i = 0;
    if (p.empty()) return std::u16string(u"\\");
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string_view::npos) j = p.size();
        if (j > i) {
            auto w = mac_to_windows(p.substr(i, j - i));
            if (!w) return std::nullopt;
            out += u'\\';
            out += *w;
        }
        i = j + 1;
    }
    if (out.empty()) out = u"\\";
    return out;
}

bool is_mac_metadata(std::string_view n) {
    static const char* const exact[] = {".DS_Store", ".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems",
                                        ".DocumentRevisions-V100", ".VolumeIcon.icns", ".localized", ".apdisk",
                                        ".com.apple.timemachine.donotpresent", ".PKInstallSandboxManager",
                                        ".PKInstallSandboxManager-SystemSoftware", ".file", ".vol", ".hotfiles.btree"};
    for (auto e : exact) if (n == e) return true;
    return n.size() >= 2 && n[0] == '.' && n[1] == '_';
}

static char16_t fold1(char16_t c) {
    if (c < 0x80) return lower_ascii(c);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return static_cast<char16_t>(c + 0x20);
    if (c >= 0x100 && c <= 0x17F) {
        // Latin Extended-A: mostly upper/lower pairs at even/odd code points, with a shifted run 0x139-0x148 and 0x179-0x17E
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return (c & 1) ? static_cast<char16_t>(c + 1) : c;
        if (c == 0x130 || c == 0x131 || c == 0x138 || c == 0x149 || c == 0x17F) return c;
        return (c & 1) ? c : static_cast<char16_t>(c + 1);
    }
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return static_cast<char16_t>(c + 0x20);
    if (c >= 0x410 && c <= 0x42F) return static_cast<char16_t>(c + 0x20);
    if (c >= 0x400 && c <= 0x40F) return static_cast<char16_t>(c + 0x50);
    return c;
}

std::u16string fold_key(std::u16string_view s) {
    std::u16string out(s);
    for (auto& c : out) c = fold1(c);
    return out;
}

std::string fold_key_utf8(std::string_view p) {
    // fast path: pure ASCII
    bool ascii = true;
    for (unsigned char c : p) if (c >= 0x80) { ascii = false; break; }
    std::string out(p);
    if (ascii) {
        for (auto& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return out;
    }
    std::u16string w;
    if (!utf8_to_utf16(p, w)) return out;   // not valid UTF-8: exact key
    std::string r;
    utf16_to_utf8(fold_key(w), r);
    return r;
}

}  // namespace wsm::macfs
