// wsm_uvc_guest_tests.cpp - the USB Video Class core of QEMU's wsm-uvc camera (packaging/qemu/wsm-uvc/uvc_core.c) and its
// frame mailbox (wsm_uvc_mailbox.h): descriptors that a UVC driver accepts, probe/commit, payloads, and the seqlock
// between the Windows writer and the QEMU reader. Linux only (tests/bus/run.sh).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "test_util.hpp"
extern "C" {
#include "uvc_core.h"
#include "wsm_uvc_mailbox.h"
}

static uvc_config sample_config(uvc_transfer t) {
    uvc_config c{};
    c.transfer = t;
    c.nformats = 5;
    c.formats[0] = {WSMUVC_FMT_MJPG, 1280, 720, 333333, 1280 * 720};
    c.formats[1] = {WSMUVC_FMT_YUY2, 640, 480, 333333, 640 * 480 * 2};
    c.formats[2] = {WSMUVC_FMT_MJPG, 640, 480, 333333, 640 * 480};
    c.formats[3] = {WSMUVC_FMT_YUY2, 641, 480, 333333, 641 * 480 * 2};   // odd width: skipped
    c.formats[4] = {WSMUVC_FMT_YUY2, 1280, 720, 1000000, 1280 * 720 * 2};
    return c;
}

// Walk a configuration descriptor the way a host stack does and check every length.
static void check_descriptors(const uvc_state& s, uvc_transfer t) {
    std::vector<uint8_t> d(4096);
    size_t n = uvc_config_descriptor(&s, d.data(), d.size());
    CHECK(n > 100);
    CHECK_EQ(size_t(d[2] | d[3] << 8), n);                 // wTotalLength
    size_t i = 0, vc_hdr = 0, vs_hdr = 0, vs_end = 0, eps = 0, ifaces = 0;
    int frames_mjpg = 0, frames_yuy2 = 0, fmt_mjpg_n = -1, fmt_yuy2_n = -1;
    int cur_iface = -1;
    while (i < n) {
        uint8_t len = d[i], type = d[i + 1];
        CHECK(len >= 2 && i + len <= n);
        if (len < 2) return;
        if (type == 4) { ifaces++; cur_iface = d[i + 2]; }
        if (type == 5) { eps++; CHECK_EQ(d[i + 2], uint8_t{UVC_EP_VIDEO}); }
        if (type == 0x24 && cur_iface == 0 && d[i + 2] == 0x01) vc_hdr = i;
        if (type == 0x24 && cur_iface == 1) {
            if (d[i + 2] == 0x01) vs_hdr = i;
            if (d[i + 2] == 0x06) fmt_mjpg_n = d[i + 4];
            if (d[i + 2] == 0x04) fmt_yuy2_n = d[i + 4];
            if (d[i + 2] == 0x07) frames_mjpg++;
            if (d[i + 2] == 0x05) {
                frames_yuy2++;
                uint16_t w = static_cast<uint16_t>(d[i + 5] | d[i + 6] << 8);
                CHECK(w % 2 == 0);
            }
            vs_end = i + len;
        }
        i += len;
    }
    CHECK_EQ(i, n);
    // VC header's wTotalLength covers header + terminals (13 + 18 + 9)
    CHECK_EQ(size_t(d[vc_hdr + 5] | d[vc_hdr + 6] << 8), size_t{40});
    // VS input header's wTotalLength covers every class-specific VS descriptor
    CHECK_EQ(size_t(d[vs_hdr + 4] | d[vs_hdr + 5] << 8), vs_end - vs_hdr);
    CHECK_EQ(d[vs_hdr + 3], uint8_t{2});                    // two formats
    CHECK_EQ(d[vs_hdr + 6], uint8_t{UVC_EP_VIDEO});
    CHECK_EQ(d[vs_hdr + 8], uint8_t{2});                    // linked to output terminal 2
    CHECK_EQ(fmt_mjpg_n, 2);
    CHECK_EQ(frames_mjpg, 2);
    CHECK_EQ(fmt_yuy2_n, 2);
    CHECK_EQ(frames_yuy2, 2);
    CHECK_EQ(eps, size_t{1});
    CHECK_EQ(ifaces, size_t(t == UVC_ISO ? 3 : 2));         // iso: VS alt 0 + alt 1
    std::vector<uint8_t> tiny(50);
    CHECK_EQ(uvc_config_descriptor(&s, tiny.data(), tiny.size()), size_t{0});
}

static void test_descriptors_and_probe() {
    for (uvc_transfer t : {UVC_ISO, UVC_BULK}) {
        static uvc_state s;
        uvc_config c = sample_config(t);
        CHECK_EQ(uvc_init(&s, &c), 0);
        check_descriptors(s, t);
        CHECK_EQ(uvc_lookup(&s, 1, 1), 1);   // MJPEG 720p
        CHECK_EQ(uvc_lookup(&s, 1, 2), 3);   // MJPEG 480p
        CHECK_EQ(uvc_lookup(&s, 2, 1), 2);   // YUY2 480p
        CHECK_EQ(uvc_lookup(&s, 2, 2), 5);   // YUY2 720p (the odd-width one is not numbered)
        CHECK_EQ(uvc_lookup(&s, 2, 3), 0);
        uint8_t p[UVC_PROBE_LEN] = {};
        CHECK_EQ(uvc_vs_request(&s, 0xA1, 0x85, 0x0100, p, 2), 2);   // GET_LEN
        CHECK_EQ(p[0], uint8_t{34});
        CHECK_EQ(uvc_vs_request(&s, 0xA1, 0x87, 0x0100, p, 34), 34);   // GET_DEF
        CHECK(p[2] == 1 && p[3] == 1);
        // a host asks for YUY2 480p with a 26-byte (UVC 1.0) probe
        std::memset(p, 0, sizeof(p));
        p[0] = 1;
        p[2] = 2;
        p[3] = 1;
        CHECK_EQ(uvc_vs_request(&s, 0x21, 0x01, 0x0100, p, 26), 0);
        std::memset(p, 0, sizeof(p));
        CHECK_EQ(uvc_vs_request(&s, 0xA1, 0x81, 0x0100, p, 34), 34);   // GET_CUR probe
        uint32_t max_frame = uint32_t(p[18] | p[19] << 8 | p[20] << 16 | uint32_t(p[21]) << 24);
        uint32_t max_payload = uint32_t(p[22] | p[23] << 8 | p[24] << 16 | uint32_t(p[25]) << 24);
        CHECK_EQ(max_frame, uint32_t{640 * 480 * 2});
        CHECK_EQ(max_payload, t == UVC_BULK ? uint32_t{UVC_BULK_PAYLOAD} : uint32_t{UVC_ISO_PACKET});
        CHECK_EQ(p[0], uint8_t{1});                          // bmHint kept
        CHECK_EQ(s.committed, 0);
        CHECK_EQ(uvc_vs_request(&s, 0x21, 0x01, 0x0200, p, 34), 0);   // COMMIT
        CHECK_EQ(s.committed, 2);
        // an unknown pair: probe answers with the current choice, commit stalls
        uint8_t bad[UVC_PROBE_LEN] = {};
        bad[2] = 7;
        bad[3] = 9;
        CHECK_EQ(uvc_vs_request(&s, 0x21, 0x01, 0x0100, bad, 34), 0);
        CHECK_EQ(uvc_vs_request(&s, 0xA1, 0x81, 0x0100, p, 34), 34);
        CHECK(p[2] == 2 && p[3] == 1);
        CHECK_EQ(uvc_vs_request(&s, 0x21, 0x01, 0x0200, bad, 34), -1);
        CHECK_EQ(uvc_vs_request(&s, 0x21, 0x01, 0x0100, bad, 10), -1);   // too short
        CHECK_EQ(uvc_vs_request(&s, 0xA1, 0x81, 0x0500, p, 34), -1);     // unknown control
        CHECK_EQ(uvc_vc_request(&s, 0xA1, 0x81, 0x0200, p, 1), 1);      // VC error code: none
    }
    uvc_config empty{};
    empty.nformats = 1;
    empty.formats[0] = {WSMUVC_FMT_YUY2, 641, 480, 333333, 0};
    static uvc_state s2;
    CHECK_EQ(uvc_init(&s2, &empty), -1);
}

static void test_payloads() {
    std::vector<uint8_t> img(100000);
    for (size_t i = 0; i < img.size(); i++) img[i] = static_cast<uint8_t>(i * 13);
    uvc_packetizer pk{};
    std::vector<uint8_t> pkt(UVC_ISO_PACKET), back;
    uint8_t fid_prev = 2;
    for (int image = 0; image < 3; image++) {
        uvc_pk_start(&pk, img.data(), static_cast<uint32_t>(img.size()));
        back.clear();
        int n = 0, eofs = 0;
        uint8_t fid = 2;
        uint32_t len;
        while ((len = uvc_pk_next(&pk, pkt.data(), UVC_ISO_PACKET)) != 0) {
            CHECK(len <= UVC_ISO_PACKET);
            CHECK_EQ(pkt[0], uint8_t{2});
            CHECK(pkt[1] & 0x80);                           // EOH
            if (fid == 2) fid = pkt[1] & 1;
            CHECK_EQ(uint8_t(pkt[1] & 1), fid);             // same FID within an image
            eofs += (pkt[1] & 2) ? 1 : 0;
            back.insert(back.end(), pkt.begin() + 2, pkt.begin() + len);
            n++;
        }
        CHECK(back == img);
        CHECK_EQ(n, int((img.size() + UVC_ISO_PACKET - 3) / (UVC_ISO_PACKET - 2)));
        CHECK_EQ(eofs, 1);
        CHECK(fid != fid_prev);                             // FID toggles per image
        fid_prev = fid;
    }
}

static void test_mailbox() {
    const uint32_t slot = 64 * 1024;
    std::vector<uint8_t> mem(wsmuvc_total_bytes(slot) + 64);
    wsmuvc_format f[1] = {{WSMUVC_FMT_MJPG, 640, 480, 333333, slot}};
    wsmuvc_init(mem.data(), slot, f, 1, "Test Cam");
    std::vector<uint8_t> out(slot), img(1000, 7);
    uint32_t fmt = 0;
    uint64_t ts = 0, last = 0;
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last), 0u);   // nothing yet
    CHECK_EQ(wsmuvc_write(mem.data(), 1, img.data(), 1000, 42), 0);
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last), 1000u);
    CHECK(fmt == 1 && ts == 42 && out[999] == 7);
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last), 0u);   // same image: skipped
    CHECK_EQ(wsmuvc_write(mem.data(), 1, img.data(), slot + 1, 0), -1);                              // too large
    // a slot caught mid-write (odd sequence) is not read
    auto* h = reinterpret_cast<wsmuvc_hdr*>(mem.data());
    CHECK_EQ(wsmuvc_write(mem.data(), 1, img.data(), 500, 43), 0);
    wsmuvc_slot_at(mem.data(), slot, h->latest)->seq++;
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last), 0u);
    wsmuvc_slot_at(mem.data(), slot, h->latest)->seq++;
    CHECK_EQ(wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last), 500u);
    // hostile header: slot size larger than the section
    std::vector<uint8_t> copy = mem;
    reinterpret_cast<wsmuvc_hdr*>(copy.data())->slot_bytes = 1u << 30;
    CHECK_EQ(wsmuvc_read_latest(copy.data(), copy.size(), out.data(), slot, &fmt, &ts, &last), 0u);
    // threaded: every image the reader accepts is internally consistent (no tearing)
    std::atomic<bool> stop{false};
    std::thread w([&] {
        std::vector<uint8_t> im(slot);
        for (uint32_t k = 1; !stop; k++) {
            std::memset(im.data(), static_cast<int>(k & 0xFF), im.size());
            wsmuvc_write(mem.data(), 1, im.data(), static_cast<uint32_t>(4096 + (k % 50) * 1000), k);
            if (k % 4 == 0) std::this_thread::sleep_for(std::chrono::microseconds(100));   // faster than any camera still
        }
    });
    int ok = 0, torn = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
    while (std::chrono::steady_clock::now() < until) {
        uint32_t n = wsmuvc_read_latest(mem.data(), mem.size(), out.data(), slot, &fmt, &ts, &last);
        if (!n) continue;
        ok++;
        uint8_t v = out[0];
        for (uint32_t j = 1; j < n; j++) if (out[j] != v) { torn++; break; }
        if (v != static_cast<uint8_t>(ts & 0xFF)) torn++;
        if (n != 4096 + (ts % 50) * 1000) torn++;
    }
    stop = true;
    w.join();
    std::printf("  mailbox stress: %d consistent images read, %d torn\n", ok, torn);
    CHECK(ok > 100);
    CHECK_EQ(torn, 0);
}

int main() {
    test_descriptors_and_probe();
    test_payloads();
    test_mailbox();
    return finish("wsm_uvc_guest_tests");
}
