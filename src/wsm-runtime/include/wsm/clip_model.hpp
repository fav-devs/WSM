// Clipboard images and rich text between Windows and macOS, host side, the pure part (no Win32;
// unit-tested on Linux in tests/wsm_clip_tests.cpp). Contract: docs/clipboard.md; the guest side is
// src/wsm-guest-agent/common/wsm_clip.c and wsm_apps.m.
//
// Plain text keeps its own path (WindowStreamer's C line and pbcopy). This adds images, HTML and RTF:
//   Mac -> Windows  "B <b64(json)>" from the guest: the host copies ~/Library/Caches/WSM/clip/<id>.<type>
//                   and puts every format on the Windows clipboard at once (windows_formats).
//   Windows -> Mac  the host writes the formats to files (plan_to_mac), copies them to
//                   ~/Library/Caches/WSM/clip-in/<id>.<type>, then sends "CLIP <b64(json)>".
// The document: {"v":1,"id":"<id>","items":[{"type":"png","bytes":1234},...]}; file names are always
// <id>.<type>, never taken from the JSON.
#pragma once
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "wsm/mini_json.hpp"
#include "wsm/notify_rules.hpp"   // base64

namespace wsm::runtime::clip {

enum class Type { Txt, Html, Rtf, Png, Dib };
constexpr int kTypes = 5;
constexpr uint64_t kMaxItem = 64ull * 1024 * 1024;   // same limits as the guest (wsm_clip.h)
constexpr uint64_t kMaxTxt = 4ull * 1024 * 1024;
constexpr size_t kMaxJson = 4096;
constexpr uint64_t kMaxPixels = 16ull * 1024 * 1024;

inline const char* type_name(Type t) {
    static const char* const n[kTypes] = {"txt", "html", "rtf", "png", "dib"};
    return n[static_cast<int>(t)];
}
inline std::optional<Type> type_from_name(const std::string& s) {
    for (int i = 0; i < kTypes; ++i)
        if (s == type_name(static_cast<Type>(i))) return static_cast<Type>(i);
    return std::nullopt;
}
inline uint64_t type_max(Type t) { return t == Type::Txt ? kMaxTxt : kMaxItem; }

// Same rule as the guest's wsm_id_valid: 1..64 of [A-Za-z0-9._-], not "." or "..".
inline bool id_valid(const std::string& id) {
    if (id.empty() || id.size() > 64 || id == "." || id == "..") return false;
    for (unsigned char c : id)
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    return true;
}

struct Item { Type type; uint64_t bytes; };
struct Doc {
    std::string id;
    std::vector<Item> items;
    bool has(Type t) const { for (auto& i : items) if (i.type == t) return true; return false; }
};

inline bool doc_valid(const Doc& d) {
    if (!id_valid(d.id) || d.items.empty() || d.items.size() > static_cast<size_t>(kTypes)) return false;
    unsigned seen = 0;
    for (auto& i : d.items) {
        unsigned bit = 1u << static_cast<int>(i.type);
        if (seen & bit) return false;
        seen |= bit;
        if (i.bytes < 1 || i.bytes > type_max(i.type)) return false;
    }
    return true;
}

inline std::string doc_json(const Doc& d) {
    std::string o = "{\"v\":1,\"id\":" + mj::quote(d.id) + ",\"items\":[";
    for (size_t i = 0; i < d.items.size(); ++i)
        o += std::string(i ? "," : "") + "{\"type\":\"" + type_name(d.items[i].type) + "\",\"bytes\":" + std::to_string(d.items[i].bytes) + "}";
    return o + "]}";
}

inline std::optional<Doc> parse_doc(const std::string& json) {
    if (json.empty() || json.size() > kMaxJson) return std::nullopt;
    mj::Value v;
    if (!mj::parse(json, v) || !v.is_obj() || v.num("v", 0) != 1) return std::nullopt;
    Doc d;
    d.id = v.str("id");
    const mj::Value* items = v.get("items");
    if (!items || !items->is_arr()) return std::nullopt;
    for (auto& it : items->a) {
        if (!it.is_obj()) return std::nullopt;
        auto t = type_from_name(it.str("type"));
        const mj::Value* b = it.get("bytes");
        if (!t || !b || b->t != mj::Value::T::Num || b->n < 1 || b->n > static_cast<double>(kMaxItem) ||
            b->n != static_cast<double>(static_cast<uint64_t>(b->n)))
            return std::nullopt;
        d.items.push_back({*t, static_cast<uint64_t>(b->n)});
    }
    if (!doc_valid(d)) return std::nullopt;
    return d;
}

// The B payload (base64 of the document), as WindowStreamer passes it on.
inline std::optional<Doc> parse_offer(const std::string& b64) {
    std::string json;
    if (b64.size() > kMaxJson * 2 || !nt::b64_decode_strict(b64, json)) return std::nullopt;
    return parse_doc(json);
}

// For WindowStreamer::send_guest_command (base64 and spaces only, well under its 61440 limit).
inline std::string clip_command(const Doc& d) { return doc_valid(d) ? "CLIP " + nt::b64_encode_str(doc_json(d)) : std::string(); }

// scp paths, relative to the guest user's home.
inline std::string remote_offer_path(const std::string& id, Type t) { return "Library/Caches/WSM/clip/" + id + "." + type_name(t); }
inline std::string remote_in_dir() { return "Library/Caches/WSM/clip-in"; }
inline std::string remote_in_path(const std::string& id, Type t) { return remote_in_dir() + "/" + id + "." + type_name(t); }

// ---------------------------------------------------------------- CF_HTML ("HTML Format")

inline size_t find_ci(const std::string& s, const std::string& needle, size_t from = 0) {
    if (needle.empty() || s.size() < needle.size()) return std::string::npos;
    for (size_t i = from; i + needle.size() <= s.size(); ++i) {
        size_t k = 0;
        while (k < needle.size() && std::tolower(static_cast<unsigned char>(s[i + k])) == needle[k]) ++k;
        if (k == needle.size()) return i;
    }
    return std::string::npos;
}
inline size_t rfind_ci(const std::string& s, const std::string& needle) {
    size_t at = std::string::npos;
    for (size_t p = find_ci(s, needle); p != std::string::npos; p = find_ci(s, needle, p + 1)) at = p;
    return at;
}

// UTF-8 HTML (a document or a fragment) as Windows' CF_HTML: a header of byte offsets, then the
// document with the fragment between <!--StartFragment--> and <!--EndFragment-->.
inline std::string cf_html_wrap(const std::string& html) {
    std::string pre = "<html><body>", frag = html, post = "</body></html>";
    const size_t open = find_ci(html, "<body"), close = rfind_ci(html, "</body");
    if (open != std::string::npos && close != std::string::npos) {
        const size_t gt = html.find('>', open);
        if (gt != std::string::npos && gt < close) {
            pre = html.substr(0, gt + 1);
            frag = html.substr(gt + 1, close - gt - 1);
            post = html.substr(close);
        }
    }
    static const std::string kStart = "<!--StartFragment-->", kEnd = "<!--EndFragment-->";
    const std::string doc = pre + kStart + frag + kEnd + post;
    auto header = [](size_t sh, size_t eh, size_t sf, size_t ef) {
        char b[200];
        std::snprintf(b, sizeof b, "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n", sh, eh, sf, ef);
        return std::string(b);
    };
    const size_t hl = header(0, 0, 0, 0).size();
    const size_t sf = hl + pre.size() + kStart.size();
    return header(hl, hl + doc.size(), sf, sf + frag.size()) + doc;
}

// The HTML in a CF_HTML block: StartHTML..EndHTML, else StartFragment..EndFragment. A charset is
// added when it names none (the bytes are UTF-8; macOS would otherwise guess another encoding).
inline std::optional<std::string> cf_html_extract(const std::string& cf) {
    auto field = [&](const char* key) -> long long {
        const std::string k = std::string(key) + ":";
        const size_t limit = cf.find('<');                     // the header ends where the markup starts
        size_t p = cf.find(k);
        if (p == std::string::npos || (limit != std::string::npos && p > limit) || (p && cf[p - 1] != '\n')) return -1;
        p += k.size();
        long long v = 0;
        size_t digits = 0;
        while (p < cf.size() && cf[p] >= '0' && cf[p] <= '9' && digits < 12) { v = v * 10 + (cf[p++] - '0'); ++digits; }
        return digits ? v : -1;
    };
    // Apps disagree on whether the size counts a trailing NUL: the end is clamped to the data.
    std::string data = cf;
    while (!data.empty() && data.back() == '\0') data.pop_back();
    auto slice = [&](long long a, long long b) -> std::optional<std::string> {
        if (a < 0 || b < 0) return std::nullopt;
        if (static_cast<unsigned long long>(b) > data.size()) b = static_cast<long long>(data.size());
        if (a >= b) return std::nullopt;
        return data.substr(static_cast<size_t>(a), static_cast<size_t>(b - a));
    };
    auto html = slice(field("StartHTML"), field("EndHTML"));
    if (!html) html = slice(field("StartFragment"), field("EndFragment"));
    if (!html) return std::nullopt;
    if (find_ci(*html, "charset") == std::string::npos) *html = "<meta charset=\"utf-8\">" + *html;
    return html;
}

// ---------------------------------------------------------------- images

inline bool png_signature(const std::string& s) { return s.size() > 8 && s.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0; }

// Offset of the pixel bits in a packed DIB, or 0 when it is not one this code accepts. Same rules as
// the guest's wsm_dib_bits_offset: header 40/108/124, 1 plane, 1/4/8/16/24/32 bpp, BI_RGB or
// BI_BITFIELDS, every pixel present.
inline size_t dib_bits_offset(const std::string& d) {
    if (d.size() < 40) return 0;
    auto u = [&](size_t o, int n) { uint32_t v = 0; for (int i = n - 1; i >= 0; --i) v = v << 8 | static_cast<unsigned char>(d[o + i]); return v; };
    const uint32_t hs = u(0, 4);
    if ((hs != 40 && hs != 108 && hs != 124) || d.size() < hs) return 0;
    const int32_t w = static_cast<int32_t>(u(4, 4)), h = static_cast<int32_t>(u(8, 4));
    const uint32_t planes = u(12, 2), bpp = u(14, 2), comp = u(16, 4), used = u(32, 4);
    if (w <= 0 || w > 65535 || h == 0 || h < -65535 || h > 65535 || planes != 1) return 0;
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return 0;
    if (comp != 0 && comp != 3) return 0;
    if (comp == 3 && bpp != 16 && bpp != 32) return 0;
    const uint64_t colors = used ? used : (bpp <= 8 ? (1u << bpp) : 0);
    if (colors > 256 || (bpp <= 8 && colors > (1u << bpp))) return 0;
    const uint64_t off = hs + (comp == 3 && hs == 40 ? 12 : 0) + colors * 4;
    const uint64_t rows = static_cast<uint64_t>(h < 0 ? -static_cast<int64_t>(h) : h);
    const uint64_t stride = ((static_cast<uint64_t>(w) * bpp + 31) / 32) * 4;
    if (off + stride * rows > d.size() || off + stride * rows > kMaxItem) return 0;
    if (static_cast<uint64_t>(w) * rows > kMaxPixels) return 0;
    return static_cast<size_t>(off);
}

inline bool rtf_signature(const std::string& s) { return s.compare(0, 5, "{\\rtf") == 0; }

// ---------------------------------------------------------------- Windows -> Mac

// What the Windows clipboard held (ClipboardBridge reads it): text as UTF-8, "HTML Format" as is,
// "Rich Text Format", the registered "PNG" format, CF_DIB. Empty = not there.
struct WinClip {
    bool has_text = false;
    std::string text, html_cf, rtf, png, dib;
};

struct Outgoing {
    Doc doc;
    std::vector<std::pair<Type, std::string>> files;   // in doc.items order
};

// The files to send for a Windows clipboard change, or nullopt when it holds nothing beyond text
// (the text path covers that). An image rides along with text, HTML or RTF only as PNG: Office and
// Excel also put a picture of every text selection on the clipboard as a bitmap, which is not worth
// copying with each copy.
inline std::optional<Outgoing> plan_to_mac(const WinClip& c, const std::string& id) {
    if (!id_valid(id)) return std::nullopt;
    Outgoing o;
    o.doc.id = id;
    auto add = [&](Type t, std::string data) {
        if (data.empty() || data.size() > type_max(t)) return false;
        o.doc.items.push_back({t, data.size()});
        o.files.emplace_back(t, std::move(data));
        return true;
    };
    std::string text = c.text;
    while (!text.empty() && text.back() == '\0') text.pop_back();
    if (c.has_text) add(Type::Txt, text);
    bool rich = false;
    if (!c.html_cf.empty())
        if (auto h = cf_html_extract(c.html_cf)) rich |= add(Type::Html, *h);
    if (rtf_signature(c.rtf)) {
        std::string r = c.rtf;
        while (!r.empty() && r.back() == '\0') r.pop_back();
        rich |= add(Type::Rtf, r);
    }
    const bool textish = c.has_text || rich;
    if (png_signature(c.png)) rich |= add(Type::Png, c.png);
    else if (!textish && dib_bits_offset(c.dib)) rich |= add(Type::Dib, c.dib);
    if (!rich || !doc_valid(o.doc)) return std::nullopt;
    return o;
}

// ---------------------------------------------------------------- Mac -> Windows

struct ToWindows {
    std::optional<std::string> text;   // UTF-8
    std::string html_cf, rtf, png, dib;
    bool any() const { return text || !html_cf.empty() || !rtf.empty() || !png.empty() || !dib.empty(); }
};

// The Windows formats for the files of an offer (each checked; a bad one is left out).
inline ToWindows windows_formats(const std::vector<std::pair<Type, std::string>>& files) {
    ToWindows w;
    for (auto& [t, data] : files) {
        if (data.empty() || data.size() > type_max(t)) continue;
        switch (t) {
            case Type::Txt: w.text = data; break;
            case Type::Html: w.html_cf = cf_html_wrap(data); break;
            case Type::Rtf: if (rtf_signature(data)) w.rtf = data; break;
            case Type::Png: if (png_signature(data)) w.png = data; break;
            case Type::Dib: if (dib_bits_offset(data)) w.dib = data; break;
        }
    }
    return w;
}

// ---------------------------------------------------------------- echo / repeat guard

inline uint64_t fnv1a(const std::string& s, uint64_t h = 1469598103934665603ull) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}
inline uint64_t content_hash(const std::vector<std::pair<Type, std::string>>& files) {
    uint64_t h = 1469598103934665603ull;
    for (auto& [t, data] : files) { h = fnv1a(type_name(t), h); h = fnv1a(std::to_string(data.size()), h); h = fnv1a(data, h); }
    return h;
}

// Windows fires several clipboard updates for one copy (Office renders formats late). The same
// content is sent to the Mac once, until something else is copied on either side.
class RepeatGuard {
public:
    bool should_send(uint64_t h) { if (have_ && h == last_) return false; last_ = h; have_ = true; return true; }
    void reset() { have_ = false; }
private:
    uint64_t last_ = 0;
    bool have_ = false;
};

inline std::string make_id(char side, int64_t now_ms, unsigned seq) {
    return std::string(1, side) + std::to_string(now_ms < 0 ? 0 : now_ms) + "-" + std::to_string(seq);
}

}  // namespace wsm::runtime::clip
