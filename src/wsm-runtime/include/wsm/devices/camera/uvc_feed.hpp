#pragma once
// uvc_feed.hpp - host side of the UVC camera route (docs/virtual-devices.md, "Camera"): which of the Windows camera's
// formats the Mac is offered through QEMU's wsm-uvc device, and the writer of the frame mailbox (wsm_uvc_mailbox.h).
// Pure C++20, no Windows APIs: unit-tested on Linux (tests/bus/wsm_camera_tests.cpp). The Media Foundation part that
// fills it is UvcFeeder in mf_camera.cpp.
//
// The mailbox's C helpers use GCC/Clang atomics; MSVC cannot compile them, so the writer here uses std::atomic_ref on
// the same fields with the same orderings (the Linux tests check this writer against the C reader).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "frames.hpp"
#include "wsm_uvc_mailbox.h"

namespace wsm::devices::camera {

// One native media type of a Windows camera (Media Foundation GetNativeMediaType).
struct NativeType {
    uint32_t fourcc = 0;   // WSMBUS_FMT_MJPG / NV12 / YUY2
    uint16_t width = 0, height = 0;
    uint32_t fps_num = 0, fps_den = 1;
};

// High-speed USB: an isochronous endpoint moves at most 3 x 1024 bytes per 125 us microframe (24.5 MB/s); a bulk
// endpoint realistically ~40 MB/s. Uncompressed YUY2 must fit in that, MJPEG is assumed to (it is ~1/10 of raw).
constexpr uint64_t kIsoBytesPerSecond = 3072ull * 8000ull;
constexpr uint64_t kBulkBytesPerSecond = 40ull << 20;

struct UvcOffer {
    std::vector<wsmuvc_format> formats;   // order = USB frame order (MJPEG first, then YUY2; largest first)
    std::vector<NativeType> source;       // the camera type each format is captured from (same order)
    uint32_t slot_bytes = 0;              // mailbox slot size (largest image)
};

inline uint32_t interval_100ns(uint32_t fps_num, uint32_t fps_den) {
    if (!fps_num || !fps_den) return 0;
    return static_cast<uint32_t>((10000000ull * fps_den + fps_num / 2) / fps_num);
}

// Upper bound used for an MJPEG image of w x h (JPEG at webcam quality is far below; a bigger image is dropped).
inline uint32_t mjpeg_max_bytes(uint32_t w, uint32_t h) { return w * h * 2u + 4096u; }

// Picks what to offer the Mac. MJPEG sizes are passed through untouched (no decode, no re-encode on Windows). YUY2 is
// offered for every size whose raw rate fits the USB budget, at the highest frame rate that does (Media Foundation
// converts NV12 to YUY2). At most WSMUVC_MAX_FORMATS entries; YUY2 keeps at least 4 slots if it has them, so a Mac app
// that wants uncompressed video always finds some.
inline UvcOffer uvc_offer(std::span<const NativeType> native, bool bulk = false, uint32_t min_fps = 5) {
    const uint64_t budget = bulk ? kBulkBytesPerSecond : kIsoBytesPerSecond;
    struct Cand {
        wsmuvc_format f;
        NativeType src;
    };
    std::vector<Cand> mj, yu;
    auto upsert = [](std::vector<Cand>& v, const Cand& c) {
        for (auto& o : v)
            if (o.f.width == c.f.width && o.f.height == c.f.height) {
                // keep the fastest rate for a size; at equal rates prefer a native YUY2 source (no conversion)
                if (c.f.interval_100ns < o.f.interval_100ns ||
                    (c.f.interval_100ns == o.f.interval_100ns && c.src.fourcc == WSMBUS_FMT_YUY2))
                    o = c;
                return;
            }
        v.push_back(c);
    };
    for (const auto& n : native) {
        if (!n.width || !n.height || n.width > kMaxDim || n.height > kMaxDim || (n.width & 1) || !n.fps_num || !n.fps_den) continue;
        const double fps = double(n.fps_num) / n.fps_den;
        if (fps < min_fps || fps > 240) continue;
        wsmuvc_format f{};
        f.width = n.width;
        f.height = n.height;
        f.interval_100ns = interval_100ns(n.fps_num, n.fps_den);
        if (n.fourcc == WSMBUS_FMT_MJPG) {
            f.fourcc = WSMUVC_FMT_MJPG;
            f.max_bytes = mjpeg_max_bytes(n.width, n.height);
            upsert(mj, {f, n});
        } else if (n.fourcc == WSMBUS_FMT_NV12 || n.fourcc == WSMBUS_FMT_YUY2) {
            f.fourcc = WSMUVC_FMT_YUY2;
            f.max_bytes = 2u * n.width * n.height;
            if (uint64_t(f.max_bytes) * uint64_t(fps + 0.5) > budget) continue;
            upsert(yu, {f, n});
        }
    }
    auto by_area = [](const Cand& ca, const Cand& cb) {
        const wsmuvc_format &a = ca.f, &b = cb.f;
        uint64_t aa = uint64_t(a.width) * a.height, bb = uint64_t(b.width) * b.height;
        return aa != bb ? aa > bb : a.width > b.width;
    };
    std::sort(mj.begin(), mj.end(), by_area);
    std::sort(yu.begin(), yu.end(), by_area);
    const size_t cap = WSMUVC_MAX_FORMATS;
    size_t n_yu = std::min(yu.size(), std::max<size_t>(cap > mj.size() ? cap - mj.size() : 0, std::min<size_t>(4, yu.size())));
    size_t n_mj = std::min(mj.size(), cap - n_yu);
    UvcOffer o;
    for (size_t i = 0; i < n_mj; i++) o.formats.push_back(mj[i].f), o.source.push_back(mj[i].src);
    for (size_t i = 0; i < n_yu; i++) o.formats.push_back(yu[i].f), o.source.push_back(yu[i].src);
    for (const auto& f : o.formats) o.slot_bytes = std::max(o.slot_bytes, f.max_bytes);
    return o;
}

// Writer side of the mailbox, on memory the caller mapped (a named section on Windows, a buffer in tests).
class UvcMailboxWriter {
public:
    static uint64_t bytes_needed(uint32_t slot_bytes) { return wsmuvc_total_bytes(slot_bytes); }

    // Lays out a fresh mailbox. `base` must be at least bytes_needed(offer.slot_bytes), 8-byte aligned.
    UvcMailboxWriter(void* base, const UvcOffer& offer, const std::string& model) : base_(static_cast<uint8_t*>(base)) {
        auto* h = hdr();
        std::memset(base_, 0, static_cast<size_t>(bytes_needed(offer.slot_bytes)));
        h->version = WSMUVC_VERSION;
        h->slot_bytes = offer.slot_bytes;
        h->nformats = static_cast<uint32_t>(std::min<size_t>(offer.formats.size(), WSMUVC_MAX_FORMATS));
        std::memcpy(h->formats, offer.formats.data(), h->nformats * sizeof(wsmuvc_format));
        std::snprintf(h->model, sizeof(h->model), "%s", model.empty() ? "WSM Camera" : model.c_str());
        h->latest = 0xFFFFFFFFu;
        std::atomic_ref<uint32_t>(h->magic).store(WSMUVC_MAGIC, std::memory_order_release);
    }

    // Takes over a mailbox that is already laid out (wsmd restarted while QEMU kept it mapped).
    static UvcMailboxWriter attach(void* base) { return UvcMailboxWriter(static_cast<uint8_t*>(base)); }

    const wsmuvc_hdr& header() const { return *hdr(); }
    // 1-based format the Mac streams (0 = nobody is watching: close the Windows camera).
    uint32_t want_format() const {
        uint32_t w = std::atomic_ref<uint32_t>(hdr()->want_format).load(std::memory_order_acquire);
        return w <= hdr()->nformats ? w : 0;   // the field is writable by QEMU: never trust it
    }
    uint32_t reader_alive() const { return std::atomic_ref<uint32_t>(hdr()->reader_alive).load(std::memory_order_acquire); }
    void set_state(uint32_t st) { std::atomic_ref<uint32_t>(hdr()->writer_state).store(st, std::memory_order_release); }

    // Publishes one image of format `fmt` (1-based). Returns false if it does not fit or the format is unknown.
    bool write(uint32_t fmt, std::span<const uint8_t> img, uint64_t capture_ns) {
        auto* h = hdr();
        if (fmt == 0 || fmt > h->nformats || img.empty() || img.size() > h->slot_bytes) return false;
        std::atomic_ref<uint32_t> latest(h->latest);
        uint32_t cur = latest.load(std::memory_order_relaxed);
        uint32_t next = cur >= WSMUVC_SLOTS ? 0 : (cur + 1) % WSMUVC_SLOTS;
        wsmuvc_slot* s = wsmuvc_slot_at(base_, h->slot_bytes, next);
        std::atomic_ref<uint32_t> seq(s->seq);
        uint32_t v = seq.load(std::memory_order_relaxed);
        seq.store(v + 1, std::memory_order_relaxed);   // odd: being written
        std::atomic_thread_fence(std::memory_order_seq_cst);
        s->format = fmt;
        s->bytes = static_cast<uint32_t>(img.size());
        s->capture_ns = capture_ns;
        std::memcpy(reinterpret_cast<uint8_t*>(s + 1), img.data(), img.size());
        seq.store(v + 2, std::memory_order_release);   // even again
        latest.store(next, std::memory_order_release);
        return true;
    }

private:
    explicit UvcMailboxWriter(uint8_t* base) : base_(base) {}
    wsmuvc_hdr* hdr() const { return reinterpret_cast<wsmuvc_hdr*>(base_); }
    uint8_t* base_;
};

// Checks a camera's MJPEG sample before it goes to the Mac: a JPEG of the negotiated size (cameras switching
// resolution mid-stream, or a truncated USB transfer on the Windows side, are dropped, never shown torn).
inline bool mjpeg_frame_ok(std::span<const uint8_t> img, const wsmuvc_format& f) {
    if (img.size() > f.max_bytes) return false;
    JpegInfo j = parse_jpeg(img);
    return j.ok && j.width == f.width && j.height == f.height;
}

} // namespace wsm::devices::camera
