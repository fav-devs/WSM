#pragma once
// Wire format of wsm_winshot (guest helper) frames, decoded incrementally. No OS dependencies, so it
// can be unit-tested without a guest. See src/wsm-guest-agent/wsm_winshot.m for the producer.
//
//   header (32 bytes, little endian): magic 'WSHT', window_id, width, height, stride, format, seq, payload
//   format 0: whole BGRA frame, payload = stride * height, stride = width * 4
//   format 1: control text (window_id 0), payload = UTF-8 bytes
//   format 2: partial frame: payload = 16 + w*h*4, first 16 bytes = x, y, w, h (u32), then the rect's rows
//   format 3: whole frame, LZ4 (raw block): payload = 4 (u32 raw size = stride * height) + compressed bytes
//   format 4: partial frame, LZ4: payload = 16 (x, y, w, h) + 4 (raw size = w*h*4) + compressed rows
//             (formats 3 and 4 only after the host sent "PROTO 3"; UI pixels shrink 5-20x, which is what
//             the ssh tunnel and its encryption had to carry uncompressed before)
//   width = height = stride = payload = 0 with format 0: the window can no longer be captured
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace wsm::runtime::winshot {

constexpr uint32_t kMagic = 0x54485357u;               // 'WSHT'
constexpr uint32_t kMaxPayload = 64u * 1024 * 1024;     // hard cap on any frame
constexpr uint32_t kMaxControl = 64u * 1024;
constexpr uint32_t kMaxDimension = 16384;

// LZ4 raw block decoder (the format of Apple's COMPRESSION_LZ4_RAW). Writes exactly `out_len` bytes or
// fails; every read and back-reference is bounds checked (the data comes from the guest).
inline bool lz4_decode_block(const uint8_t* in, size_t in_len, uint8_t* out, size_t out_len) {
    const uint8_t* ip = in;
    const uint8_t* const iend = in + in_len;
    uint8_t* op = out;
    uint8_t* const oend = out + out_len;
    while (ip < iend) {
        const unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do { if (ip >= iend) return false; b = *ip++; lit += b; } while (b == 255);
        }
        if (static_cast<size_t>(iend - ip) < lit || static_cast<size_t>(oend - op) < lit) return false;
        std::memcpy(op, ip, lit);
        ip += lit; op += lit;
        if (ip == iend) break;                              // the last sequence has literals only
        if (iend - ip < 2) return false;
        const size_t off = static_cast<size_t>(ip[0]) | (static_cast<size_t>(ip[1]) << 8);
        ip += 2;
        if (off == 0 || off > static_cast<size_t>(op - out)) return false;
        size_t ml = token & 15u;
        if (ml == 15) {
            unsigned b;
            do { if (ip >= iend) return false; b = *ip++; ml += b; } while (b == 255);
        }
        ml += 4;
        if (static_cast<size_t>(oend - op) < ml) return false;
        const uint8_t* m = op - off;
        if (off >= ml) { std::memcpy(op, m, ml); op += ml; }
        else for (size_t i = 0; i < ml; ++i) *op++ = m[i];  // overlapping copy (runs of one colour)
    }
    return op == oend;
}

struct Event {
    enum Kind { Control, Full, Partial, Gone } kind = Control;
    uint32_t wid = 0, width = 0, height = 0, seq = 0;
    uint32_t x = 0, y = 0, w = 0, h = 0;               // Partial: changed rectangle
    std::string text;                                  // Control
    const uint8_t* px = nullptr;                       // Full / Partial: BGRA rows, tight (valid during the call)
    size_t px_len = 0;
    size_t wire_len = 0;                               // payload bytes on the wire (compressed size for LZ4 frames)
    bool compressed = false;
};

class FrameDecoder {
public:
    // Appends bytes and calls `sink` for each complete frame. Returns false on a protocol error
    // (bad magic, oversize or inconsistent frame): the connection must be dropped; error() says why.
    bool feed(const uint8_t* data, size_t n, const std::function<void(const Event&)>& sink) {
        if (!error_.empty()) return false;
        buf_.insert(buf_.end(), data, data + n);
        for (;;) {
            const size_t avail = buf_.size() - pos_;
            if (avail < 32) break;
            uint32_t h[8];
            std::memcpy(h, buf_.data() + pos_, 32);
            if (h[0] != kMagic) return fail("bad magic");
            const uint32_t wid = h[1], width = h[2], height = h[3], stride = h[4], format = h[5], seq = h[6], payload = h[7];
            if (payload > kMaxPayload) return fail("payload too large");
            // Reject inconsistent headers before waiting for (up to 64 MB of) body.
            if (format == 1 && payload > kMaxControl) return fail("control frame too large");
            if (format == 0 && !(width == 0 && height == 0 && stride == 0 && payload == 0) &&
                (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension || stride != width * 4u ||
                 static_cast<uint64_t>(payload) != static_cast<uint64_t>(stride) * height))
                return fail("bad full frame header");
            if (format == 2 && (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension || payload < 16))
                return fail("bad partial frame header");
            if (format == 3 && (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension ||
                                stride != width * 4u || payload < 4))
                return fail("bad compressed frame header");
            if (format == 4 && (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension || payload < 20))
                return fail("bad compressed partial frame header");
            if (format > 4) return fail("unknown format");
            if (avail < 32u + payload) break;           // wait for the rest
            const uint8_t* body = buf_.data() + pos_ + 32;
            Event e;
            e.wid = wid; e.width = width; e.height = height; e.seq = seq;
            e.wire_len = payload;
            if (format == 1) {
                if (payload > kMaxControl) return fail("control frame too large");
                e.kind = Event::Control;
                e.text.assign(reinterpret_cast<const char*>(body), payload);
            } else if (format == 0) {
                if (width == 0 && height == 0 && stride == 0 && payload == 0) e.kind = Event::Gone;
                else {
                    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension) return fail("bad dimensions");
                    if (stride != width * 4u || static_cast<uint64_t>(payload) != static_cast<uint64_t>(stride) * height)
                        return fail("inconsistent full frame");
                    e.kind = Event::Full; e.px = body; e.px_len = payload;
                }
            } else if (format == 2) {
                if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension || payload < 16)
                    return fail("bad partial frame");
                uint32_t r[4];
                std::memcpy(r, body, 16);
                e.x = r[0]; e.y = r[1]; e.w = r[2]; e.h = r[3];
                if (e.w == 0 || e.h == 0 || static_cast<uint64_t>(e.x) + e.w > width || static_cast<uint64_t>(e.y) + e.h > height ||
                    static_cast<uint64_t>(payload) != 16u + static_cast<uint64_t>(e.w) * e.h * 4u)
                    return fail("inconsistent partial frame");
                e.kind = Event::Partial; e.px = body + 16; e.px_len = payload - 16;
            } else if (format == 3) {
                uint32_t raw = 0;
                std::memcpy(&raw, body, 4);
                if (static_cast<uint64_t>(raw) != static_cast<uint64_t>(width) * height * 4u || raw > kMaxPayload)
                    return fail("inconsistent compressed frame");
                out_.resize(raw);
                if (!lz4_decode_block(body + 4, payload - 4, out_.data(), raw)) return fail("bad LZ4 data");
                e.kind = Event::Full; e.px = out_.data(); e.px_len = raw; e.compressed = true;
            } else if (format == 4) {
                uint32_t r[5];
                std::memcpy(r, body, 20);
                e.x = r[0]; e.y = r[1]; e.w = r[2]; e.h = r[3];
                if (e.w == 0 || e.h == 0 || static_cast<uint64_t>(e.x) + e.w > width || static_cast<uint64_t>(e.y) + e.h > height ||
                    static_cast<uint64_t>(r[4]) != static_cast<uint64_t>(e.w) * e.h * 4u || r[4] > kMaxPayload)
                    return fail("inconsistent compressed partial frame");
                out_.resize(r[4]);
                if (!lz4_decode_block(body + 20, payload - 20, out_.data(), r[4])) return fail("bad LZ4 data");
                e.kind = Event::Partial; e.px = out_.data(); e.px_len = r[4]; e.compressed = true;
            } else {
                return fail("unknown format");
            }
            sink(e);
            pos_ += 32u + payload;
        }
        if (pos_ == buf_.size()) { buf_.clear(); pos_ = 0; }                 // keeps capacity: no per-frame allocation
        else if (pos_ > (1u << 20)) { buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos_)); pos_ = 0; }
        return true;
    }
    const std::string& error() const { return error_; }
    size_t buffered() const { return buf_.size() - pos_; }

private:
    bool fail(const char* why) { error_ = why; return false; }
    std::vector<uint8_t> buf_;
    std::vector<uint8_t> out_;                         // decompressed pixels of the current LZ4 frame (capacity kept)
    size_t pos_ = 0;
    std::string error_;
};

// ---- PLACE (set a Mac window's frame through Accessibility, src/wsm-guest-agent/common/wsm_place.h) ----

// "ax=granted" in the helper's HELLO: it may place windows (and type text).
inline bool hello_ax(const std::string& hello) {
    const size_t at = hello.find(" ax=");
    return at != std::string::npos && hello.compare(at + 4, 7, "granted") == 0 &&
           (at + 11 == hello.size() || hello[at + 11] == ' ');
}

// The command line (no newline), or "" when the frame cannot be asked for (the helper's limits).
inline std::string place_command(uint32_t wid, int x, int y, int w, int h) {
    constexpr int kMax = 32000;
    if (wid == 0 || wid > 999999999u || w < 1 || h < 1 || w > kMax || h > kMax || x < -kMax || x > kMax || y < -kMax || y > kMax) return {};
    return "PLACE " + std::to_string(wid) + " " + std::to_string(x) + " " + std::to_string(y) + " " + std::to_string(w) + " " +
           std::to_string(h);
}

struct PlaceReply {
    enum Kind { None, Placed, Error } kind = None;     // None: not a reply to PLACE (or malformed)
    uint32_t wid = 0;
    int x = 0, y = 0, w = 0, h = 0;                    // Placed: the frame the window really has now
    std::string why;                                   // Error
};

namespace detail {
inline bool place_int(const std::string& s, size_t& i, long lo, long hi, long& out) {
    size_t j = i;
    const bool neg = j < s.size() && s[j] == '-';
    if (neg) ++j;
    const size_t start = j;
    long v = 0;
    while (j < s.size() && s[j] >= '0' && s[j] <= '9' && j - start < 10) v = v * 10 + (s[j++] - '0');
    if (j == start || (j < s.size() && s[j] != ' ')) return false;
    if (neg) v = -v;
    if (v < lo || v > hi) return false;
    out = v;
    i = j < s.size() ? j + 1 : j;
    return true;
}
} // namespace detail

// "PLACED <wid> <x> <y> <w> <h>" or "ERR place <wid> <reason>".
inline PlaceReply parse_place_reply(const std::string& text) {
    PlaceReply r;
    long v[5] = {};
    if (text.rfind("PLACED ", 0) == 0) {
        size_t i = 7;
        const long lo[5] = {1, -32000, -32000, 0, 0}, hi[5] = {999999999, 32000, 32000, 32000, 32000};
        for (int k = 0; k < 5; ++k)
            if (!detail::place_int(text, i, lo[k], hi[k], v[k])) return {};
        if (i != text.size() || text.back() == ' ') return {};
        r.kind = PlaceReply::Placed;
        r.wid = static_cast<uint32_t>(v[0]);
        r.x = static_cast<int>(v[1]); r.y = static_cast<int>(v[2]); r.w = static_cast<int>(v[3]); r.h = static_cast<int>(v[4]);
        return r;
    }
    if (text.rfind("ERR place ", 0) == 0) {
        size_t i = 10;
        if (!detail::place_int(text, i, 1, 999999999, v[0])) return {};   // "ERR place bad arguments": no window to match
        r.kind = PlaceReply::Error;
        r.wid = static_cast<uint32_t>(v[0]);
        r.why = text.substr(i);
        return r;
    }
    return r;
}

// ---- Canvas display (docs/step-b-canvas-display.md): WARP, DISPLAYS, WINSTATE, FULLSCREEN ----
//   WARP <x> <y>            -> "WARPED <x> <y>" | "ERR warp <reason>"         move the guest cursor (global CG points)
//   DISPLAYS                -> "DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;..."  (also sent unasked when it changes)
//   WINSTATE <wid>          -> "WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1" | "ERR winstate <wid> <reason>"
//   FULLSCREEN <wid> <0|1>  -> "FULLSCREEN <wid> <0|1>" (the state afterwards) | "ERR fullscreen <wid> <reason>"
// A helper without these answers "ERR unknown command: <CMD>"; its HELLO lacks " canvas=1".

inline bool hello_flag(const std::string& hello, const std::string& token) {
    for (size_t at = hello.find(" " + token); at != std::string::npos; at = hello.find(" " + token, at + 1)) {
        const size_t end = at + 1 + token.size();
        if (end == hello.size() || hello[end] == ' ') return true;
    }
    return false;
}
// The helper knows WARP/DISPLAYS/WINSTATE/FULLSCREEN.
inline bool hello_canvas(const std::string& hello) { return hello_flag(hello, "canvas=1"); }

inline std::string warp_command(int x, int y) {
    if (x < -32000 || x > 32000 || y < -32000 || y > 32000) return {};
    return "WARP " + std::to_string(x) + " " + std::to_string(y);
}
inline std::string winstate_command(uint32_t wid) {
    if (wid == 0 || wid > 999999999u) return {};
    return "WINSTATE " + std::to_string(wid);
}
inline std::string fullscreen_command(uint32_t wid, bool on) {
    if (wid == 0 || wid > 999999999u) return {};
    return "FULLSCREEN " + std::to_string(wid) + (on ? " 1" : " 0");
}

// "ERR unknown command: WARP" (an older helper) answers that command too, as a refusal.
inline bool unknown_command_reply(const std::string& text, const std::string& cmd) {
    const std::string p = "ERR unknown command: ";
    return text.rfind(p, 0) == 0 && text.compare(p.size(), std::string::npos, cmd) == 0;
}

struct WarpReply { enum Kind { None, Warped, Error } kind = None; int x = 0, y = 0; std::string why; };
inline WarpReply parse_warp_reply(const std::string& text) {
    WarpReply r;
    if (text.rfind("WARPED ", 0) == 0) {
        size_t i = 7;
        long x = 0, y = 0;
        if (!detail::place_int(text, i, -32000, 32000, x) || !detail::place_int(text, i, -32000, 32000, y) || i != text.size() ||
            text.back() == ' ')
            return {};
        r.kind = WarpReply::Warped; r.x = static_cast<int>(x); r.y = static_cast<int>(y);
        return r;
    }
    if (text.rfind("ERR warp", 0) == 0 || unknown_command_reply(text, "WARP")) { r.kind = WarpReply::Error; r.why = text; }
    return r;
}

// ---- Multi display (docs/multi-display.md): ARRANGE, HELLO " arrange=1" ----
//   ARRANGE <id>,<x>,<y>;<id>,<x>,<y>...  -> "ARRANGED <n>" | "ERR arrange <reason>"   set each display's origin (global CG points)
inline bool hello_arrange(const std::string& hello) { return hello_flag(hello, "arrange=1"); }
struct ArrangeItem { uint32_t id = 0; int x = 0, y = 0; };
inline std::string arrange_command(const std::vector<ArrangeItem>& items) {
    if (items.empty() || items.size() > 8) return {};
    std::string c = "ARRANGE ";
    for (size_t i = 0; i < items.size(); ++i) {
        const ArrangeItem& it = items[i];
        if (it.id == 0 || it.x < -32000 || it.x > 32000 || it.y < -32000 || it.y > 32000) return {};
        c += (i ? ";" : "") + std::to_string(it.id) + "," + std::to_string(it.x) + "," + std::to_string(it.y);
    }
    return c;
}
struct ArrangeReply { enum Kind { None, Arranged, Error } kind = None; int n = 0; std::string why; };
inline ArrangeReply parse_arrange_reply(const std::string& text) {
    ArrangeReply r;
    if (text.rfind("ARRANGED ", 0) == 0) {
        long n = 0;
        size_t i = 9;
        if (i >= text.size() || text.size() - i > 3) return {};
        for (; i < text.size(); ++i) { if (text[i] < '0' || text[i] > '9') return {}; n = n * 10 + (text[i] - '0'); }
        r.kind = ArrangeReply::Arranged; r.n = static_cast<int>(n);
        return r;
    }
    if (text.rfind("ERR arrange", 0) == 0 || unknown_command_reply(text, "ARRANGE")) { r.kind = ArrangeReply::Error; r.why = text; }
    return r;
}

struct DisplayInfo {
    uint32_t id = 0;
    int x = 0, y = 0, w = 0, h = 0;
    double scale = 1.0;
    bool main = false;
    bool operator==(const DisplayInfo&) const = default;
};
namespace detail {
// A non-negative decimal like 1, 2, 1.5, 0.75 (at most 4 fraction digits), 0.25..8.
inline bool parse_scale(const std::string& s, double& out) {
    if (s.empty() || s.size() > 8) return false;
    long num = 0, den = 1;
    bool dot = false, digit = false;
    for (char c : s) {
        if (c == '.' && !dot) { dot = true; continue; }
        if (c < '0' || c > '9') return false;
        digit = true;
        num = num * 10 + (c - '0');
        if (dot) { den *= 10; if (den > 10000) return false; }
    }
    const double v = static_cast<double>(num) / static_cast<double>(den);
    if (!digit || v < 0.25 || v > 8) return false;
    out = v;
    return true;
}
// A display id: CGDirectDisplayID is a u32 (10 digits; Windows' long is 32-bit, so not place_int).
inline bool parse_u32_field(const std::string& s, uint32_t& out) {
    if (s.empty() || s.size() > 10) return false;
    unsigned long long v = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + static_cast<unsigned>(c - '0'); }
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}
inline bool parse_long_field(const std::string& s, long lo, long hi, long& out) {
    size_t i = 0;
    std::string t = s;
    if (!place_int(t, i, lo, hi, out)) return false;
    return i == t.size();
}
} // namespace detail

// "DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;..." -> the list (n entries, at most 16). nullopt-like: false.
inline bool parse_displays_reply(const std::string& text, std::vector<DisplayInfo>& out) {
    if (text.rfind("DISPLAYS ", 0) != 0) return false;
    size_t i = 9;
    long n = 0;
    if (!detail::place_int(text, i, 0, 16, n)) return false;
    std::vector<DisplayInfo> ds;
    const std::string rest = i <= text.size() ? text.substr(i) : std::string();
    if (n == 0) { if (!rest.empty()) return false; out.clear(); return true; }
    size_t start = 0;
    while (start <= rest.size()) {
        size_t end = rest.find(';', start);
        const std::string item = rest.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (item.empty()) return false;
        std::vector<std::string> f;
        size_t p = 0;
        for (;;) {
            size_t c = item.find(',', p);
            f.push_back(item.substr(p, c == std::string::npos ? std::string::npos : c - p));
            if (c == std::string::npos) break;
            p = c + 1;
        }
        if (f.size() != 7) return false;
        long x, y, w, h, m;
        DisplayInfo d;
        if (!detail::parse_u32_field(f[0], d.id) || !detail::parse_long_field(f[1], -32000, 32000, x) ||
            !detail::parse_long_field(f[2], -32000, 32000, y) || !detail::parse_long_field(f[3], 1, 32000, w) ||
            !detail::parse_long_field(f[4], 1, 32000, h) || !detail::parse_scale(f[5], d.scale) || !detail::parse_long_field(f[6], 0, 1, m))
            return false;
        d.x = static_cast<int>(x); d.y = static_cast<int>(y);
        d.w = static_cast<int>(w); d.h = static_cast<int>(h); d.main = m == 1;
        ds.push_back(d);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (static_cast<long>(ds.size()) != n) return false;
    out = std::move(ds);
    return true;
}

struct WinStateReply {
    enum Kind { None, State, Error } kind = None;
    uint32_t wid = 0;
    bool fullscreen = false, minimized = false, modal = false;
    std::string role, why;
};
// "WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1" or "ERR winstate <wid> <reason>".
inline WinStateReply parse_winstate_reply(const std::string& text) {
    WinStateReply r;
    long wid = 0;
    if (text.rfind("WINSTATE ", 0) == 0) {
        size_t i = 9;
        if (!detail::place_int(text, i, 1, 999999999, wid)) return {};
        const std::string rest = text.substr(i);
        auto field = [&](const std::string& key, std::string& v) {
            const std::string k = key + "=";
            size_t at = rest.rfind(k, 0) == 0 ? 0 : rest.find(" " + k);
            if (at == std::string::npos) return false;
            if (at != 0) ++at;
            const size_t b = at + k.size(), e = rest.find(' ', b);
            v = rest.substr(b, e == std::string::npos ? std::string::npos : e - b);
            return true;
        };
        std::string fs, mn, md, role;
        if (!field("fullscreen", fs) || !field("minimized", mn) || !field("modal", md) || !field("role", role)) return {};
        auto flag = [](const std::string& v, bool& out) { if (v != "0" && v != "1") return false; out = v == "1"; return true; };
        if (!flag(fs, r.fullscreen) || !flag(mn, r.minimized) || !flag(md, r.modal) || role.empty() || role.size() > 64) return {};
        for (char c : role) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return {};
        r.kind = WinStateReply::State; r.wid = static_cast<uint32_t>(wid); r.role = role;
        return r;
    }
    if (text.rfind("ERR winstate ", 0) == 0) {
        size_t i = 13;
        if (!detail::place_int(text, i, 1, 999999999, wid)) return {};
        r.kind = WinStateReply::Error; r.wid = static_cast<uint32_t>(wid); r.why = text.substr(i);
    }
    return r;
}


// ---- Traffic lights (docs/window-mode-path.md Q3): CHROME, WINBTN ----
//   CHROME <wid>                      -> "CHROME <wid> active=0|1 close=x,y,w,h min=x,y,w,h zoom=x,y,w,h" | "ERR chrome <wid> <reason>"
//                                        rects in points relative to the window's corner; "-" = the window has no such button
//   WINBTN <wid> close|min|zoom|restore -> "WINBTN <wid> <what> OK" | "ERR winbtn <wid> <what> <reason>"
// A helper without these answers "ERR unknown command: CHROME|WINBTN"; its HELLO lacks " winbtn=1".
inline bool hello_winbtn(const std::string& hello) { return hello_flag(hello, "winbtn=1"); }

inline std::string chrome_command(uint32_t wid) {
    if (wid == 0 || wid > 999999999u) return {};
    return "CHROME " + std::to_string(wid);
}
inline std::string winbtn_command(uint32_t wid, const std::string& what) {
    if (wid == 0 || wid > 999999999u) return {};
    if (what != "close" && what != "min" && what != "zoom" && what != "restore") return {};
    return "WINBTN " + std::to_string(wid) + " " + what;
}

struct ChromeReply {
    enum Kind { None, State, Error } kind = None;
    uint32_t wid = 0;
    bool active = false;
    bool present[3] = {false, false, false};       // close, min, zoom
    int rect[3][4] = {};                           // x, y, w, h
    std::string why;
};
inline ChromeReply parse_chrome_reply(const std::string& text) {
    ChromeReply r;
    auto split = [](const std::string& s) {
        std::vector<std::string> v; size_t i = 0;
        while (i < s.size()) { size_t j = s.find(' ', i); if (j == std::string::npos) j = s.size(); if (j > i) v.push_back(s.substr(i, j - i)); i = j + 1; }
        return v;
    };
    auto num = [](const std::string& s, long lo, long hi, long& out) {
        size_t i = 0; if (s.empty()) return false;
        if (!detail::place_int(s, i, lo, hi, out)) return false;
        return i == s.size();
    };
    const auto t = split(text);
    if (t.size() >= 2 && t[0] == "CHROME") {
        long wid = 0;
        if (t.size() != 6 || !num(t[1], 1, 999999999, wid)) return {};
        if (t[2] != "active=0" && t[2] != "active=1") return {};
        r.active = t[2] == "active=1";
        static const char* keys[3] = {"close=", "min=", "zoom="};
        for (int k = 0; k < 3; ++k) {
            const std::string& f = t[3 + k];
            if (f.rfind(keys[k], 0) != 0) return {};
            const std::string v = f.substr(std::string(keys[k]).size());
            if (v == "-") continue;
            long n[4]; size_t at = 0;
            for (int q = 0; q < 4; ++q) {
                size_t comma = v.find(',', at);
                const std::string part = v.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                if (!num(part, -100000, 100000, n[q])) return {};
                if (q < 3 && comma == std::string::npos) return {};
                at = comma == std::string::npos ? v.size() : comma + 1;
            }
            r.present[k] = true;
            for (int q = 0; q < 4; ++q) r.rect[k][q] = static_cast<int>(n[q]);
        }
        r.kind = ChromeReply::State; r.wid = static_cast<uint32_t>(wid);
        return r;
    }
    if (text.rfind("ERR chrome ", 0) == 0) {
        size_t i = 11; long wid = 0;
        if (!detail::place_int(text, i, 1, 999999999, wid)) return {};
        r.kind = ChromeReply::Error; r.wid = static_cast<uint32_t>(wid); r.why = text.substr(i);
    }
    return r;
}

struct WinbtnReply { enum Kind { None, Done, Error } kind = None; uint32_t wid = 0; std::string what, why; };
inline WinbtnReply parse_winbtn_reply(const std::string& text) {
    WinbtnReply r;
    auto pre = [&](const char* p, size_t& i) { const size_t n = std::string(p).size(); if (text.rfind(p, 0) != 0) return false; i = n; return true; };
    size_t i = 0; long wid = 0;
    const bool ok = pre("WINBTN ", i);
    if (!ok && !pre("ERR winbtn ", i)) return r;
    if (!detail::place_int(text, i, 1, 999999999, wid)) return {};
    const size_t sp = text.find(' ', i);
    r.wid = static_cast<uint32_t>(wid);
    r.what = text.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
    const std::string rest = sp == std::string::npos ? "" : text.substr(sp + 1);
    if (ok) { if (rest != "OK") return {}; r.kind = WinbtnReply::Done; }
    else { r.kind = WinbtnReply::Error; r.why = rest; }
    return r;
}
struct FullscreenReply { enum Kind { None, Done, Error } kind = None; uint32_t wid = 0; bool on = false; std::string why; };
inline FullscreenReply parse_fullscreen_reply(const std::string& text) {
    FullscreenReply r;
    long wid = 0, on = 0;
    if (text.rfind("FULLSCREEN ", 0) == 0) {
        size_t i = 11;
        if (!detail::place_int(text, i, 1, 999999999, wid) || !detail::place_int(text, i, 0, 1, on) || i != text.size() || text.back() == ' ') return {};
        r.kind = FullscreenReply::Done; r.wid = static_cast<uint32_t>(wid); r.on = on == 1;
        return r;
    }
    if (text.rfind("ERR fullscreen ", 0) == 0) {
        size_t i = 15;
        if (!detail::place_int(text, i, 1, 999999999, wid)) return {};
        r.kind = FullscreenReply::Error; r.wid = static_cast<uint32_t>(wid); r.why = text.substr(i);
    }
    return r;
}

} // namespace wsm::runtime::winshot
