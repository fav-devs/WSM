#pragma once
// Wire format of wsm_winshot (guest helper) frames, decoded incrementally. No OS dependencies, so it
// can be unit-tested without a guest. See src/wsm-guest-agent/wsm_winshot.m for the producer.
//
//   header (32 bytes, little endian): magic 'WSHT', window_id, width, height, stride, format, seq, payload
//   format 0: whole BGRA frame, payload = stride * height, stride = width * 4
//   format 1: control text (window_id 0), payload = UTF-8 bytes
//   format 2: partial frame: payload = 16 + w*h*4, first 16 bytes = x, y, w, h (u32), then the rect's rows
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

struct Event {
    enum Kind { Control, Full, Partial, Gone } kind = Control;
    uint32_t wid = 0, width = 0, height = 0, seq = 0;
    uint32_t x = 0, y = 0, w = 0, h = 0;               // Partial: changed rectangle
    std::string text;                                  // Control
    const uint8_t* px = nullptr;                       // Full / Partial: BGRA rows, tight (valid during the call)
    size_t px_len = 0;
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
            if (format > 2) return fail("unknown format");
            if (avail < 32u + payload) break;           // wait for the rest
            const uint8_t* body = buf_.data() + pos_ + 32;
            Event e;
            e.wid = wid; e.width = width; e.height = height; e.seq = seq;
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
    size_t pos_ = 0;
    std::string error_;
};

} // namespace wsm::runtime::winshot
