// wsm_camera_guest_tests.cpp - the Mac-side reassembler (src/wsm-guest-agent/camera/wsm_cam_reasm.c, C) against the host's
// FrameSender (C++) over a real ring: whole images arrive intact, lost or forged fragments never corrupt one. Linux only.
#include <cstring>
#include <random>
#include <vector>

#include "wsm/devices/camera/frames.hpp"
#include "test_util.hpp"
extern "C" {
#include "wsm_bus_ring.h"
#include "wsm_cam_reasm.h"
}

using namespace wsm;
using namespace wsm::devices::camera;

static void fill(std::vector<uint8_t>& img, uint32_t seed) {
    for (size_t i = 0; i < img.size(); i++) img[i] = static_cast<uint8_t>((i * 131 + seed * 7) ^ (i >> 9));
}

static int drain(wsmbus_ring_view& rx, wsmcam_reasm& r, std::vector<std::vector<uint8_t>>& done) {
    wsmbus_frame f;
    const uint8_t* p;
    int rc, n = 0;
    while ((rc = wsmbus_ring_peek(&rx, &f, &p)) == 1) {
        if (wsmcam_reasm_feed(&r, &f, p) == 1) {
            done.emplace_back(r.buf, r.buf + r.hdr.bytes);
            n++;
        }
        wsmbus_ring_consume(&rx);
    }
    CHECK(rc == 0);
    return n;
}

static void test_stream() {
    std::vector<uint8_t> mem(bus::ring_bytes(1u << 22));   // room for 2 images: drops happen
    bus::Ring::format(mem.data(), static_cast<uint32_t>(mem.size()));
    bus::Ring tx;
    tx.attach(mem.data(), static_cast<uint32_t>(mem.size()));
    wsmbus_ring_view rx{};
    CHECK_EQ(wsmbus_ring_attach(&rx, mem.data(), static_cast<uint32_t>(mem.size())), 0);
    wsmbus_cam_format fmt{WSMBUS_FMT_NV12, 1280, 720, 30, 1};
    std::vector<uint8_t> buf(1280 * 720 * 3 / 2);
    static wsmcam_reasm r;
    wsmcam_reasm_init(&r, buf.data(), static_cast<uint32_t>(buf.size()), &fmt);
    FrameSender s(300000);   // not a divisor of the image: the last fragment is short
    std::vector<uint8_t> img(buf.size());
    std::vector<std::vector<uint8_t>> done;
    std::vector<uint32_t> sent_seeds;
    for (uint32_t i = 0; i < 60; i++) {   // the Mac reads only every 3rd frame time: the host drops whole images
        fill(img, i);
        wsmbus_cam_frame h{WSMBUS_FMT_NV12, 1280, 720, static_cast<uint32_t>(img.size()), 1280, i * 33333333ull};
        if (s.send(tx, h, img) == 0) sent_seeds.push_back(i);
        if (i % 3 == 2) drain(rx, r, done);
    }
    drain(rx, r, done);
    CHECK(s.stats().dropped > 0);
    CHECK_EQ(done.size(), sent_seeds.size());
    for (size_t k = 0; k < done.size(); k++) {
        fill(img, sent_seeds[k]);
        CHECK(done[k] == img);
    }
    CHECK_EQ(r.dropped, uint64_t{0});
    CHECK_EQ(r.rejected, uint64_t{0});
}

static void test_hostile_fragments() {
    wsmbus_cam_format fmt{WSMBUS_FMT_YUY2, 64, 16, 30, 1};
    std::vector<uint8_t> buf(64 * 16 * 2);
    static wsmcam_reasm r;
    wsmcam_reasm_init(&r, buf.data(), static_cast<uint32_t>(buf.size()), &fmt);
    auto first = [](wsmbus_cam_frame h, uint32_t extra) {
        std::vector<uint8_t> v(sizeof(h) + extra, 0x55);
        std::memcpy(v.data(), &h, sizeof(h));
        return v;
    };
    wsmbus_frame f{};
    f.type = WSMBUS_CAM_FRAME;
    // header claims more bytes than the buffer: rejected
    auto a = first({WSMBUS_FMT_YUY2, 64, 16, 1u << 20, 128, 0}, 16);
    f.flags = WSMBUS_FF_FIRST;
    f.len = static_cast<uint32_t>(a.size());
    f.aux = 1;
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, a.data()), 0);
    CHECK_EQ(r.rejected, uint64_t{1});
    // wrong format (not what OPEN asked for): rejected
    auto b = first({WSMBUS_FMT_NV12, 64, 16, 64 * 16 * 3 / 2, 64, 0}, 16);
    f.len = static_cast<uint32_t>(b.size());
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, b.data()), 0);
    CHECK_EQ(r.rejected, uint64_t{2});
    // valid start, then a fragment of another image number: the partial image is dropped
    auto c = first({WSMBUS_FMT_YUY2, 64, 16, 2048, 128, 0}, 1000);
    f.len = static_cast<uint32_t>(c.size());
    f.aux = 2;
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, c.data()), 0);
    std::vector<uint8_t> more(1048, 1);
    wsmbus_frame g = f;
    g.flags = WSMBUS_FF_LAST;
    g.aux = 3;
    g.len = static_cast<uint32_t>(more.size());
    CHECK_EQ(wsmcam_reasm_feed(&r, &g, more.data()), 0);
    CHECK_EQ(r.dropped, uint64_t{1});
    // overflow by the continuation: rejected, nothing written past the buffer (ASan would see it)
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, c.data()), 0);
    std::vector<uint8_t> big(5000, 2);
    g.aux = 2;
    g.len = static_cast<uint32_t>(big.size());
    CHECK_EQ(wsmcam_reasm_feed(&r, &g, big.data()), 0);
    CHECK_EQ(r.rejected, uint64_t{3});
    // LAST that leaves the image short: rejected
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, c.data()), 0);
    g.len = 10;
    CHECK_EQ(wsmcam_reasm_feed(&r, &g, big.data()), 0);
    CHECK_EQ(r.rejected, uint64_t{4});
    // and a correct one still works afterwards
    CHECK_EQ(wsmcam_reasm_feed(&r, &f, c.data()), 0);
    g.len = 1048;
    CHECK_EQ(wsmcam_reasm_feed(&r, &g, more.data()), 1);
    CHECK_EQ(r.images, uint64_t{1});
    // random garbage frames never crash
    std::mt19937 rng(5);
    std::vector<uint8_t> junk(4096);
    for (int i = 0; i < 20000; i++) {
        for (auto& x : junk) x = static_cast<uint8_t>(rng());
        wsmbus_frame h{};
        h.type = WSMBUS_CAM_FRAME;
        h.flags = static_cast<uint16_t>(rng() & 7);
        h.aux = rng() & 3;
        h.len = rng() % 4096;
        if (i % 7 == 0) {   // well-formed header with random sizes
            wsmbus_cam_frame ch{WSMBUS_FMT_YUY2, 64, 16, static_cast<uint32_t>(rng() % 4000), 128, 0};
            std::memcpy(junk.data(), &ch, sizeof(ch));
        }
        wsmcam_reasm_feed(&r, &h, junk.data());
    }
    CHECK(r.got <= r.cap);
}

int main() {
    test_stream();
    test_hostile_fragments();
    return finish("wsm_camera_guest_tests");
}
