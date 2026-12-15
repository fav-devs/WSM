#pragma once
// Camera frames for the WSM bus (docs/virtual-devices.md, "Camera"): format checks, format choice, the descriptor the
// host announces, and the sender that cuts one image into CAM_FRAME fragments. Pure C++20, no Windows API: the Media
// Foundation side (mf_camera.hpp) and the tests use it.
//
// Raw layouts carried on the bus (stride = bytes per row of the first plane, >= the minimum):
//   NV12  Y plane stride*h, then interleaved CbCr plane stride*(h/2); w and h even      (preferred: no decoding on the Mac)
//   YUY2  stride*h, stride >= 2*w; w even
//   MJPG  one JPEG image (baseline or progressive), stride 0 (used by the QEMU UVC route, see uvc/)
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "../../bus/ring.hpp"
#include "../../bus/wsm_bus_devices.h"

namespace wsm::devices::camera {

constexpr uint32_t kMaxDim = 4096;

inline const char* fourcc_name(uint32_t f) {
    switch (f) {
    case WSMBUS_FMT_NV12: return "NV12";
    case WSMBUS_FMT_YUY2: return "YUY2";
    case WSMBUS_FMT_MJPG: return "MJPG";
    default: return "?";
    }
}

inline uint32_t min_stride(uint32_t fourcc, uint32_t w) {
    return fourcc == WSMBUS_FMT_YUY2 ? 2 * w : fourcc == WSMBUS_FMT_NV12 ? w : 0;
}

// Image bytes of a raw frame; 0 = invalid (unknown fourcc, odd size, stride too small, too large).
inline uint64_t raw_frame_bytes(uint32_t fourcc, uint32_t w, uint32_t h, uint32_t stride) {
    if (w == 0 || h == 0 || w > kMaxDim || h > kMaxDim || (w & 1)) return 0;
    if (stride < min_stride(fourcc, w) || stride > 4 * kMaxDim) return 0;
    if (fourcc == WSMBUS_FMT_NV12) return (h & 1) ? 0 : uint64_t{stride} * h + uint64_t{stride} * (h / 2);
    if (fourcc == WSMBUS_FMT_YUY2) return uint64_t{stride} * h;
    return 0;
}

inline bool valid_format(const wsmbus_cam_format& f) {
    if (f.fps_num == 0 || f.fps_den == 0 || f.fps_num / f.fps_den > 240) return false;
    if (f.fourcc == WSMBUS_FMT_MJPG) return f.width && f.height && f.width <= kMaxDim && f.height <= kMaxDim;
    return raw_frame_bytes(f.fourcc, f.width, f.height, min_stride(f.fourcc, f.width)) != 0;
}
inline double fps_of(const wsmbus_cam_format& f) { return f.fps_den ? double(f.fps_num) / f.fps_den : 0; }
inline bool same_format(const wsmbus_cam_format& a, const wsmbus_cam_format& b) {
    return a.fourcc == b.fourcc && a.width == b.width && a.height == b.height && a.fps_num == b.fps_num && a.fps_den == b.fps_den;
}

// ---- JPEG: enough parsing to refuse garbage and read the size (decoding is the consumer's business) --------------------
struct JpegInfo {
    bool ok = false;
    uint16_t width = 0, height = 0;
    uint8_t components = 0;
    bool progressive = false;
    bool has_huffman = false;   // many webcams send "AVI1" MJPEG without DHT: the consumer inserts the standard tables
};
inline JpegInfo parse_jpeg(std::span<const uint8_t> d) {
    JpegInfo r;
    if (d.size() < 4 || d[0] != 0xFF || d[1] != 0xD8) return r;   // SOI
    size_t i = 2;
    bool sof = false;
    while (i + 4 <= d.size()) {
        if (d[i] != 0xFF) return r;
        uint8_t m = d[i + 1];
        if (m == 0xFF) { i++; continue; }                          // fill byte
        if (m == 0xD9) return r;                                    // EOI before any scan
        if (m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }   // no length
        size_t len = (size_t{d[i + 2]} << 8) | d[i + 3];
        if (len < 2 || i + 2 + len > d.size()) return r;
        const uint8_t* s = d.data() + i + 4;
        if ((m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7) || (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF)) {
            if (len < 8) return r;
            r.height = static_cast<uint16_t>((s[1] << 8) | s[2]);
            r.width = static_cast<uint16_t>((s[3] << 8) | s[4]);
            r.components = s[5];
            r.progressive = m == 0xC2 || m == 0xC6 || m == 0xCA || m == 0xCE;
            if (!r.width || !r.height || r.width > kMaxDim || r.height > kMaxDim || (r.components != 1 && r.components != 3)) return r;
            sof = true;
        } else if (m == 0xC4) {
            r.has_huffman = true;
        } else if (m == 0xDA) {   // start of scan: entropy data follows; the image must end with EOI
            if (!sof) return r;
            size_t end = d.size();
            while (end > i && d[end - 1] == 0x00) end--;   // some cameras pad the buffer with zeros
            r.ok = end >= 2 && d[end - 2] == 0xFF && d[end - 1] == 0xD9;
            return r;
        }
        i += 2 + len;
    }
    return r;
}

// ---- format choice ------------------------------------------------------------------------------------------------
struct Want {
    uint16_t width = 1280, height = 720;
    double fps = 30;
    bool raw_only = true;   // the bus path: the Mac extension takes NV12/YUY2 only (Media Foundation decodes MJPEG for us)
};
// Index of the best format, -1 if none fits. Prefers: exact size, then the smallest size >= wanted, then the largest
// smaller; then frame rate closest to (and not below) the wanted one; then NV12 > YUY2 > MJPG.
inline int choose_format(std::span<const wsmbus_cam_format> list, const Want& w) {
    int best = -1;
    double best_score = 1e300;
    for (size_t i = 0; i < list.size(); i++) {
        const auto& f = list[i];
        if (!valid_format(f)) continue;
        if (w.raw_only && f.fourcc == WSMBUS_FMT_MJPG) continue;
        double area = double(f.width) * f.height, want_area = double(w.width) * w.height;
        double size_pen = (f.width == w.width && f.height == w.height) ? 0
                          : area >= want_area ? 1 + (area - want_area) / want_area
                                              : 10 + (want_area - area) / want_area;
        double fps = fps_of(f);
        double fps_pen = fps >= w.fps - 0.5 ? (fps - w.fps) / 1000 : 1 + (w.fps - fps) / w.fps;
        double fmt_pen = f.fourcc == WSMBUS_FMT_NV12 ? 0 : f.fourcc == WSMBUS_FMT_YUY2 ? 0.0001 : 0.0002;
        double score = size_pen * 100 + fps_pen + fmt_pen;
        if (score < best_score) { best_score = score; best = static_cast<int>(i); }
    }
    return best;
}

// DEV_ANNOUNCE descriptor for a camera (at most WSMBUS_CAM_MAX_FORMATS formats, invalid ones skipped).
inline std::vector<uint8_t> make_descriptor(const std::string& model, std::span<const wsmbus_cam_format> formats) {
    wsmbus_cam_desc d{};
    d.version = 1;
    std::snprintf(d.model, sizeof(d.model), "%s", model.c_str());
    for (const auto& f : formats) {
        if (d.nformats == WSMBUS_CAM_MAX_FORMATS) break;
        if (valid_format(f)) d.formats[d.nformats++] = f;
    }
    std::vector<uint8_t> out(sizeof(d));
    std::memcpy(out.data(), &d, sizeof(d));
    return out;
}

// ---- sending one image as fragments -------------------------------------------------------------------------------
struct SendStats {
    uint64_t frames = 0, dropped = 0, bytes = 0;
};

class FrameSender {
public:
    // max_fragment: payload bytes per ring frame (0 = as large as the ring allows, capped at 256 KiB).
    explicit FrameSender(uint32_t max_fragment = 0) : max_frag_(max_fragment) {}

    // Returns 0 (sent), 1 (dropped: the Mac is behind; never block the capture thread) or < 0 (invalid image / ring error).
    // A frame is sent completely or not at all: room for every fragment is checked first.
    int send(bus::Ring& ring, const wsmbus_cam_frame& hdr, std::span<const uint8_t> image) {
        if (hdr.bytes != image.size()) return WSMBUS_E_INVAL;
        if (hdr.fourcc == WSMBUS_FMT_MJPG) {
            if (!parse_jpeg(image).ok) return WSMBUS_E_INVAL;
        } else if (raw_frame_bytes(hdr.fourcc, hdr.width, hdr.height, hdr.stride) != image.size()) {
            return WSMBUS_E_INVAL;
        }
        const uint32_t frag = fragment_size(ring);
        if (frag <= sizeof(wsmbus_cam_frame)) return WSMBUS_E_TOOBIG;
        // fragment count and total ring bytes
        const uint64_t first_data = frag - sizeof(wsmbus_cam_frame);
        uint64_t rest = image.size() > first_data ? image.size() - first_data : 0;
        uint64_t n_more = (rest + frag - 1) / frag;
        uint64_t need = bus::frame_bytes(static_cast<uint32_t>(sizeof(wsmbus_cam_frame) + std::min<uint64_t>(first_data, image.size())));
        if (n_more) need += (n_more - 1) * bus::frame_bytes(frag) + bus::frame_bytes(static_cast<uint32_t>(rest - (n_more - 1) * frag));
        need += bus::frame_bytes(frag);   // worst case: one wrap of the ring skips up to a whole fragment
        frame_no_++;
        if (ring.free_bytes() < need) {
            stats_.dropped++;
            return 1;
        }
        size_t off = std::min<size_t>(static_cast<size_t>(first_data), image.size());
        int rc = ring.write(WSMBUS_CAM_FRAME, static_cast<uint16_t>(WSMBUS_FF_FIRST | WSMBUS_FF_KEY | (off == image.size() ? WSMBUS_FF_LAST : 0)),
                            frame_no_, hdr.capture_ns, bus::as_bytes(hdr), image.subspan(0, off));
        while (rc == 0 && off < image.size()) {
            size_t n = std::min<size_t>(frag, image.size() - off);
            rc = ring.write(WSMBUS_CAM_FRAME, static_cast<uint16_t>(off + n == image.size() ? WSMBUS_FF_LAST : 0), frame_no_,
                            hdr.capture_ns, image.subspan(off, n));
            off += n;
        }
        if (rc == WSMBUS_E_AGAIN) {   // cannot happen after the room check unless the consumer is broken: count as drop
            stats_.dropped++;
            return 1;
        }
        if (rc) return rc;
        stats_.frames++;
        stats_.bytes += image.size();
        return 0;
    }
    const SendStats& stats() const { return stats_; }
    uint32_t frame_number() const { return frame_no_; }

private:
    uint32_t fragment_size(const bus::Ring& ring) const {
        uint32_t m = ring.max_payload();
        uint32_t f = max_frag_ ? std::min(max_frag_, m) : std::min<uint32_t>(m, 256u << 10);
        return f & ~uint32_t{WSMBUS_FRAME_ALIGN - 1};
    }
    uint32_t max_frag_;
    uint32_t frame_no_ = 0;
    SendStats stats_;
};

// Pack a raw image with an arbitrary source stride (Media Foundation buffers) into a tight bus layout.
inline void pack_nv12(const uint8_t* y, uint32_t y_stride, const uint8_t* uv, uint32_t uv_stride, uint32_t w, uint32_t h,
                      std::vector<uint8_t>& out) {
    out.resize(size_t{w} * h + size_t{w} * (h / 2));
    for (uint32_t r = 0; r < h; r++) std::memcpy(out.data() + size_t{r} * w, y + size_t{r} * y_stride, w);
    for (uint32_t r = 0; r < h / 2; r++) std::memcpy(out.data() + size_t{w} * h + size_t{r} * w, uv + size_t{r} * uv_stride, w);
}

} // namespace wsm::devices::camera
