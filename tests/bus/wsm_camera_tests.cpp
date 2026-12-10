// wsm_camera_tests.cpp - pure camera parts of the host (wsm/devices/camera/frames.hpp): JPEG checks, raw sizes, format
// choice, descriptor, fragmenting, and the UVC route (uvc_feed.hpp: format offer, mailbox writer). Runs on Linux (tests/bus/run.sh) and in the Windows CMake build.
#include <cstdio>
#include <vector>

#include "wsm/devices/camera/frames.hpp"
#include "wsm/devices/camera/uvc_feed.hpp"
#include "test_util.hpp"

using namespace wsm;
using namespace wsm::devices::camera;

// A minimal baseline JPEG skeleton: SOI, DQT stub, SOF0 (w x h, 3 comps), DHT stub, SOS, entropy bytes, EOI.
static std::vector<uint8_t> fake_jpeg(uint16_t w, uint16_t h, bool with_eoi = true, bool with_dht = true) {
    std::vector<uint8_t> j = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 0x00, 0x01,
                              0xFF, 0xC0, 0x00, 0x11, 0x08, uint8_t(h >> 8), uint8_t(h), uint8_t(w >> 8), uint8_t(w), 0x03,
                              0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01};
    if (with_dht) j.insert(j.end(), {0xFF, 0xC4, 0x00, 0x03, 0x00});
    j.insert(j.end(), {0xFF, 0xDA, 0x00, 0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00});
    for (int i = 0; i < 300; i++) j.push_back(static_cast<uint8_t>(i * 7));
    if (with_eoi) j.insert(j.end(), {0xFF, 0xD9});
    return j;
}

static void test_jpeg() {
    auto j = fake_jpeg(1280, 720);
    auto info = parse_jpeg(j);
    CHECK(info.ok);
    CHECK_EQ(info.width, uint16_t{1280});
    CHECK_EQ(info.height, uint16_t{720});
    CHECK_EQ(info.components, uint8_t{3});
    CHECK(info.has_huffman && !info.progressive);
    CHECK(!parse_jpeg(fake_jpeg(640, 480, false)).ok);       // truncated (no EOI)
    auto avi1 = parse_jpeg(fake_jpeg(640, 480, true, false));
    CHECK(avi1.ok && !avi1.has_huffman);                      // webcam MJPEG without Huffman tables: still valid
    auto padded = fake_jpeg(320, 240);
    padded.insert(padded.end(), 64, 0);
    CHECK(parse_jpeg(padded).ok);                             // zero padding after EOI tolerated
    std::vector<uint8_t> junk(1000, 0xAB);
    CHECK(!parse_jpeg(junk).ok);
    auto bad_len = j;
    bad_len[4] = 0xFF;                                        // a segment length running past the end
    CHECK(!parse_jpeg(bad_len).ok);
    CHECK(!parse_jpeg(std::span<const uint8_t>(j.data(), 3)).ok);
}

static void test_sizes_and_choice() {
    CHECK_EQ(raw_frame_bytes(WSMBUS_FMT_NV12, 1280, 720, 1280), uint64_t{1280 * 720 * 3 / 2});
    CHECK_EQ(raw_frame_bytes(WSMBUS_FMT_YUY2, 640, 480, 1280), uint64_t{640 * 480 * 2});
    CHECK_EQ(raw_frame_bytes(WSMBUS_FMT_NV12, 641, 480, 642), uint64_t{0});   // odd width
    CHECK_EQ(raw_frame_bytes(WSMBUS_FMT_YUY2, 640, 480, 1000), uint64_t{0});  // stride too small
    CHECK_EQ(raw_frame_bytes(WSMBUS_FMT_NV12, 8192, 64, 8192), uint64_t{0});  // too large
    std::vector<wsmbus_cam_format> f = {
        {WSMBUS_FMT_MJPG, 1920, 1080, 30, 1}, {WSMBUS_FMT_YUY2, 1280, 720, 10, 1}, {WSMBUS_FMT_NV12, 1280, 720, 30, 1},
        {WSMBUS_FMT_YUY2, 1280, 720, 30, 1},  {WSMBUS_FMT_NV12, 640, 480, 30, 1},  {WSMBUS_FMT_NV12, 0, 0, 30, 1},
    };
    CHECK_EQ(choose_format(f, Want{}), 2);                    // 720p30 NV12
    Want hd;
    hd.width = 1920;
    hd.height = 1080;
    CHECK_EQ(choose_format(f, hd), 2);                        // raw only: no 1080p raw, so the largest smaller one
    hd.raw_only = false;
    CHECK_EQ(choose_format(f, hd), 0);                        // MJPEG allowed (UVC route)
    Want small;
    small.width = 320;
    small.height = 240;
    CHECK_EQ(choose_format(f, small), 4);                     // smallest size >= wanted
    std::vector<wsmbus_cam_format> none = {{WSMBUS_FMT_MJPG, 1280, 720, 30, 1}};
    CHECK_EQ(choose_format(none, Want{}), -1);
    auto desc = make_descriptor("Logitech C920", f);
    wsmbus_cam_desc d;
    std::memcpy(&d, desc.data(), sizeof(d));
    CHECK_EQ(d.nformats, 5u);                                 // the invalid 0x0 one is skipped
    CHECK_EQ(std::string(d.model), std::string("Logitech C920"));
}

static void test_sender() {
    std::vector<uint8_t> mem(bus::ring_bytes(1u << 22));     // 4 MiB
    bus::Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
    bus::Ring tx, rx;
    tx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    rx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    std::vector<uint8_t> img(1280 * 720 * 3 / 2);
    for (size_t i = 0; i < img.size(); i++) img[i] = static_cast<uint8_t>(i * 31);
    wsmbus_cam_frame h{WSMBUS_FMT_NV12, 1280, 720, static_cast<uint32_t>(img.size()), 1280, 777};
    FrameSender s(512u << 10);
    CHECK_EQ(s.send(tx, h, img), 0);
    // fragments: FIRST carries the header, LAST closes, all share the frame number
    std::vector<uint8_t> back;
    bus::Frame f;
    int n = 0;
    bool first = false, last = false;
    while (rx.peek(f) == 1) {
        CHECK_EQ(f.hdr.aux, 1u);
        CHECK_EQ(f.hdr.ts_ns, uint64_t{777});
        const uint8_t* p = f.payload;
        uint32_t len = f.hdr.len;
        if (f.hdr.flags & WSMBUS_FF_FIRST) { first = true; p += sizeof(wsmbus_cam_frame); len -= sizeof(wsmbus_cam_frame); }
        last = (f.hdr.flags & WSMBUS_FF_LAST) != 0;
        back.insert(back.end(), p, p + len);
        rx.consume();
        n++;
    }
    CHECK(first && last && n == 3);                           // 1.38 MB in 512 KiB fragments
    CHECK(back == img);
    // full ring: whole frames dropped, never half frames
    int sent = 0, dropped = 0;
    for (int i = 0; i < 6; i++) (s.send(tx, h, img) == 0 ? sent : dropped)++;
    CHECK_EQ(sent, 2);
    CHECK_EQ(dropped, 4);
    CHECK_EQ(s.stats().dropped, uint64_t{4});
    // invalid images are refused
    wsmbus_cam_frame bad = h;
    bad.bytes = 100;
    CHECK(s.send(tx, bad, std::span<const uint8_t>(img.data(), 100)) < 0);
    auto j = fake_jpeg(640, 480, false);
    wsmbus_cam_frame jh{WSMBUS_FMT_MJPG, 640, 480, static_cast<uint32_t>(j.size()), 0, 0};
    CHECK(s.send(tx, jh, j) < 0);
}

static void test_pack_nv12() {
    const uint32_t w = 6, h = 4, ys = 8, uvs = 8;
    std::vector<uint8_t> y(ys * h), uv(uvs * h / 2), out;
    for (size_t i = 0; i < y.size(); i++) y[i] = static_cast<uint8_t>(i);
    for (size_t i = 0; i < uv.size(); i++) uv[i] = static_cast<uint8_t>(100 + i);
    pack_nv12(y.data(), ys, uv.data(), uvs, w, h, out);
    CHECK_EQ(out.size(), size_t{w * h * 3 / 2});
    CHECK_EQ(out[6], uint8_t{8});                             // row 1 starts at source offset 8
    CHECK_EQ(out[w * h + 6], uint8_t{108});
}

static void test_uvc_offer() {
    // A typical 1080p webcam: MJPEG at every size, raw YUY2 at a few, NV12 from a driver that exposes it, junk.
    std::vector<NativeType> n = {
        {WSMBUS_FMT_MJPG, 1920, 1080, 30, 1}, {WSMBUS_FMT_MJPG, 1280, 720, 30, 1}, {WSMBUS_FMT_MJPG, 1280, 720, 15, 1},
        {WSMBUS_FMT_MJPG, 640, 480, 30, 1},   {WSMBUS_FMT_YUY2, 1920, 1080, 5, 1}, {WSMBUS_FMT_YUY2, 1280, 720, 10, 1},
        {WSMBUS_FMT_YUY2, 640, 480, 30, 1},   {WSMBUS_FMT_NV12, 320, 240, 30, 1},  {WSMBUS_FMT_YUY2, 640, 480, 2, 1},
        {0x12345678, 640, 480, 30, 1},        {WSMBUS_FMT_MJPG, 0, 480, 30, 1},    {WSMBUS_FMT_MJPG, 641, 480, 30, 1},
        {WSMBUS_FMT_MJPG, 800, 600, 30000, 1001},
    };
    UvcOffer o = uvc_offer(n);
    // MJPEG: 1920x1080, 1280x720 (30 fps kept over 15), 800x600, 640x480. YUY2 within 24.5 MB/s: 1280x720@10 (18.4 MB/s),
    // 640x480@30 (18.4), 320x240@30 from NV12; 1920x1080@5 is 20.7 MB/s: fits too.
    CHECK_EQ(o.formats.size(), size_t{8});
    CHECK(o.formats[0].fourcc == WSMUVC_FMT_MJPG && o.formats[0].width == 1920);
    CHECK(o.formats[1].width == 1280 && o.formats[1].interval_100ns == 333333);
    CHECK(o.formats[2].width == 800 && o.formats[2].interval_100ns == 333667);   // 29.97 fps
    CHECK(o.formats[3].width == 640 && o.formats[3].fourcc == WSMUVC_FMT_MJPG);
    CHECK(o.formats[4].fourcc == WSMUVC_FMT_YUY2 && o.formats[4].width == 1920 && o.formats[4].interval_100ns == 2000000);
    CHECK(o.formats[7].fourcc == WSMUVC_FMT_YUY2 && o.formats[7].width == 320 && o.formats[7].max_bytes == 320u * 240 * 2);
    CHECK_EQ(o.slot_bytes, 1920u * 1080 * 2 + 4096);
    CHECK_EQ(o.source.size(), o.formats.size());
    CHECK(o.source[7].fourcc == WSMBUS_FMT_NV12 && o.source[1].fps_num == 30);   // captured from NV12, converted
    // 1280x720 YUY2 at 30 fps does not fit iso (55 MB/s) nor bulk: dropped; 640x480 at 30 fits both.
    std::vector<NativeType> raw = {{WSMBUS_FMT_YUY2, 1280, 720, 30, 1}, {WSMBUS_FMT_YUY2, 640, 480, 30, 1}};
    CHECK_EQ(uvc_offer(raw).formats.size(), size_t{1});
    CHECK_EQ(uvc_offer(raw, true).formats.size(), size_t{1});
    // Many sizes: at most 16, and YUY2 keeps 4 places even when MJPEG alone would fill the table.
    std::vector<NativeType> many;
    for (uint16_t i = 1; i <= 20; i++) {
        many.push_back({WSMBUS_FMT_MJPG, uint16_t(160 + 32 * i), uint16_t(120 + 16 * i), 30, 1});
        many.push_back({WSMBUS_FMT_YUY2, uint16_t(32 * i), uint16_t(24 * i), 30, 1});
    }
    UvcOffer m = uvc_offer(many);
    CHECK_EQ(m.formats.size(), size_t{16});
    size_t yuy2 = 0;
    for (const auto& f : m.formats) yuy2 += f.fourcc == WSMUVC_FMT_YUY2;
    CHECK_EQ(yuy2, size_t{4});
    CHECK(uvc_offer(std::vector<NativeType>{}).formats.empty());
}

static void test_uvc_mailbox_writer() {
    std::vector<NativeType> n = {{WSMBUS_FMT_MJPG, 640, 480, 30, 1}, {WSMBUS_FMT_YUY2, 320, 240, 30, 1}};
    UvcOffer o = uvc_offer(n);
    std::vector<uint64_t> mem(UvcMailboxWriter::bytes_needed(o.slot_bytes) / 8 + 1);
    UvcMailboxWriter w(mem.data(), o, "Integrated Camera");
    CHECK_EQ(w.header().magic, WSMUVC_MAGIC);
    CHECK_EQ(w.header().nformats, 2u);
    CHECK(std::string(w.header().model) == "Integrated Camera");
    CHECK_EQ(w.want_format(), 0u);
    auto* h = reinterpret_cast<wsmuvc_hdr*>(mem.data());
    h->want_format = 2;
    CHECK_EQ(w.want_format(), 2u);
    h->want_format = 99;                                       // garbage from the reader side
    CHECK_EQ(w.want_format(), 0u);
    auto j = fake_jpeg(640, 480);
    CHECK(mjpeg_frame_ok(j, o.formats[0]));
    CHECK(!mjpeg_frame_ok(fake_jpeg(1280, 720), o.formats[0]));   // size changed mid-stream
    CHECK(!mjpeg_frame_ok(fake_jpeg(640, 480, false), o.formats[0]));
    CHECK(!w.write(0, j, 1) && !w.write(3, j, 1));
    UvcMailboxWriter again = UvcMailboxWriter::attach(mem.data());   // a restarted wsmd keeps the layout
    CHECK_EQ(again.header().nformats, 2u);
    CHECK_EQ(again.want_format(), 0u);
    std::vector<uint8_t> huge(o.slot_bytes + 1);
    CHECK(!w.write(1, huge, 1));
#if defined(__GNUC__) || defined(__clang__)
    // The C reader QEMU uses (wsm_uvc_mailbox.h) reads what this C++ writer wrote, never twice.
    std::vector<uint8_t> out(o.slot_bytes);
    uint32_t fmt = 0;
    uint64_t ts = 0, last = 0;
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size() * 8, out.data(), o.slot_bytes, &fmt, &ts, &last), 0u);
    for (int k = 0; k < 7; k++) {
        std::vector<uint8_t> img(320 * 240 * 2, uint8_t(k));
        CHECK(w.write(2, img, 1000u + k));
        uint32_t got = wsmuvc_read_latest(mem.data(), mem.size() * 8, out.data(), o.slot_bytes, &fmt, &ts, &last);
        CHECK(got == img.size() && fmt == 2 && ts == 1000u + k && out[0] == uint8_t(k) && out[got - 1] == uint8_t(k));
        CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size() * 8, out.data(), o.slot_bytes, &fmt, &ts, &last), 0u);
    }
#endif
}

int main() {
    test_jpeg();
    test_sizes_and_choice();
    test_sender();
    test_pack_nv12();
    test_uvc_offer();
    test_uvc_mailbox_writer();
    return finish("wsm_camera_tests");
}
