// wsm_bt_guest_tests.cpp - the USB side of QEMU's wsm-bt Bluetooth dongle (packaging/qemu/wsm-bt/btusb_core.c) and the
// HCI link between it and wsmd (wsm_bt_link.h, bt_link.hpp): command intake, ACL reassembly, endpoint staging, the
// rings with wrap-around and corruption, and the C (QEMU) and C++ (wsmd) sides against each other, also across threads.
// Linux only (tests/bus/run.sh).
#include <atomic>
#include <cstddef>
#include <cstring>
#include <thread>
#include <vector>

#include "test_util.hpp"
#include "wsm/devices/bluetooth/bt_link.hpp"
extern "C" {
#include "btusb_core.h"
#include "wsm_bt_link.h"
}

using wsm::devices::bt::LinkView;

namespace {

struct Link {
    std::vector<uint8_t> mem;
    explicit Link(uint32_t ring = 4096) : mem(static_cast<size_t>(wsmbt_total_bytes(ring)) + 64) {
        const uint8_t addr[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
        LinkView::init(mem.data(), ring, addr);
    }
    void* base() { return mem.data(); }
};

std::vector<uint8_t> pattern(uint32_t n, uint8_t seed) {
    std::vector<uint8_t> v(n);
    for (uint32_t i = 0; i < n; i++) v[i] = static_cast<uint8_t>(seed + i * 7);
    return v;
}

void test_commands_and_requests() {
    CHECK(btusb_is_hci_command(0x20, 0));    // class, device: the Bluetooth spec (bRequest 0)
    CHECK(btusb_is_hci_command(0x21, 0));    // class, interface 0: what macOS 12+ sends (with bRequest 0xE0)
    CHECK(btusb_is_hci_command(0x20, 7));    // device recipient: wIndex does not matter
    CHECK(!btusb_is_hci_command(0x21, 3));   // class request to another interface (the DFU one)
    CHECK(!btusb_is_hci_command(0xA0, 0));   // IN
    CHECK(!btusb_is_hci_command(0xA1, 0));
    CHECK(!btusb_is_hci_command(0x40, 0));   // vendor
    CHECK(!btusb_is_hci_command(0x41, 0));
    CHECK(!btusb_is_hci_command(0x22, 0));   // endpoint recipient
    CHECK(!btusb_is_hci_command(0x00, 0));   // standard
    const uint8_t reset[] = {0x03, 0x0C, 0x00};
    CHECK_EQ(btusb_cmd_check(reset, 3), 0);
    const uint8_t name[] = {0x13, 0x0C, 0x02, 'a', 'b'};
    CHECK_EQ(btusb_cmd_check(name, 5), 0);
    CHECK_EQ(btusb_cmd_check(name, 4), -1);  // length byte says 2, one byte missing
    CHECK_EQ(btusb_cmd_check(reset, 2), -1);
}

void test_dfu_and_setup_words() {
    uint8_t d[8] = {};
    CHECK_EQ(btusb_dfu_request(0xA1, 3, d, sizeof(d)), 6);   // GETSTATUS: OK, appIDLE
    CHECK(d[0] == 0 && d[4] == 0);
    CHECK_EQ(btusb_dfu_request(0xA1, 3, d, 5), -1);          // too short a buffer
    CHECK_EQ(btusb_dfu_request(0xA1, 5, d, 1), 1);           // GETSTATE
    CHECK_EQ(d[0], uint8_t{0});
    CHECK_EQ(btusb_dfu_request(0x21, 0, d, 0), -1);          // DETACH: no firmware download, ever
    CHECK_EQ(btusb_dfu_request(0x21, 1, d, 0), -1);          // DNLOAD
    CHECK_EQ(btusb_dfu_request(0xA1, 2, d, 8), -1);          // UPLOAD
    CHECK_EQ(btusb_dfu_request(0x21, 4, d, 0), 0);           // CLRSTATUS
    CHECK_EQ(btusb_dfu_request(0x21, 6, d, 0), 0);           // ABORT
    CHECK_EQ(btusb_dfu_request(0x41, 4, d, 0), -1);          // vendor, not DFU
    uint32_t w[2];
    btusb_setup_words(0x21, 0xE0, 0, 0, 3, w);                // macOS's HCI Reset
    CHECK_EQ(w[0], 0x0000E021u);
    CHECK_EQ(w[1], 0x00030000u);
    btusb_setup_words(0x80, 6, 0x0600, 0x0409, 10, w);
    CHECK_EQ(w[0], 0x06000680u);
    CHECK_EQ(w[1], 0x000A0409u);
}

struct Emitted {
    std::vector<std::vector<uint8_t>> packets;
    static void emit(void* o, const uint8_t* p, uint32_t n) { static_cast<Emitted*>(o)->packets.emplace_back(p, p + n); }
};

std::vector<uint8_t> acl(uint16_t handle, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> v = {static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8), static_cast<uint8_t>(payload.size()),
                              static_cast<uint8_t>(payload.size() >> 8)};
    v.insert(v.end(), payload.begin(), payload.end());
    return v;
}

void test_acl_reassembly() {
    static btusb_acl_rx rx;
    std::memset(&rx, 0, sizeof(rx));
    Emitted e;
    auto a = acl(0x2040, pattern(27, 1)), b = acl(0x0040, pattern(300, 9)), c = acl(0x2041, {});
    std::vector<uint8_t> stream = a;
    stream.insert(stream.end(), b.begin(), b.end());
    stream.insert(stream.end(), c.begin(), c.end());
    // byte by byte, then in 64-byte USB packets, then all at once: always the same three packets
    for (uint32_t chunk : {1u, 3u, 64u, 1000u}) {
        e.packets.clear();
        for (size_t i = 0; i < stream.size(); i += chunk) {
            uint32_t n = static_cast<uint32_t>(std::min<size_t>(chunk, stream.size() - i));
            btusb_acl_feed(&rx, stream.data() + i, n, Emitted::emit, &e);
        }
        CHECK_EQ(e.packets.size(), size_t{3});
        if (e.packets.size() == 3) {
            CHECK(e.packets[0] == a);
            CHECK(e.packets[1] == b);
            CHECK(e.packets[2] == c);
        }
        CHECK_EQ(rx.have, 0u);
    }
    // a header announcing more than the controller allows is thrown away
    const uint8_t bad[] = {0x40, 0x00, 0xFF, 0x7F, 1, 2, 3};
    e.packets.clear();
    btusb_acl_feed(&rx, bad, sizeof(bad), Emitted::emit, &e);
    CHECK(e.packets.empty());
    CHECK_EQ(rx.dropped, 1u);
    CHECK_EQ(rx.have, 0u);
    btusb_acl_feed(&rx, a.data(), static_cast<uint32_t>(a.size()), Emitted::emit, &e);   // and the next one is fine
    CHECK_EQ(e.packets.size(), size_t{1});
}

void test_ring_c_and_cpp() {
    Link l;
    LinkView v(l.base(), l.mem.size());
    CHECK(v.valid());
    CHECK_EQ(wsmbt_check(l.base(), l.mem.size()), 4096u);
    CHECK_EQ(wsmbt_check(l.base(), 4096), 0u);   // too small for its rings
    // h2c: QEMU (C) pushes, wsmd (C++) pops, many times around the ring with odd sizes (padding at the end)
    uint8_t type = 0;
    std::vector<uint8_t> got;
    for (int i = 0; i < 400; i++) {
        auto p = pattern(static_cast<uint32_t>(1 + (i * 37) % 600), static_cast<uint8_t>(i));
        CHECK_EQ(wsmbt_push(l.base(), WSMBT_H2C, i % 2 ? WSMBT_ACL : WSMBT_CMD, p.data(), static_cast<uint32_t>(p.size())), 0);
        CHECK_EQ(v.pop(type, got), static_cast<int32_t>(p.size()));
        CHECK(got == p);
        CHECK_EQ(type, uint8_t(i % 2 ? WSMBT_ACL : WSMBT_CMD));
    }
    CHECK_EQ(v.pop(type, got), 0);
    // c2h: wsmd (C++) pushes, QEMU (C) pops; fill until full, then drain
    int pushed = 0;
    while (v.push(WSMBT_EVT, pattern(250, static_cast<uint8_t>(pushed)).data(), 250)) pushed++;
    CHECK(pushed >= 14 && pushed <= 16);   // 4096 / 256
    uint8_t buf[WSMBT_MAX_PACKET];
    for (int i = 0; i < pushed; i++) {
        CHECK_EQ(wsmbt_peek_type(l.base(), WSMBT_C2H), uint8_t{WSMBT_EVT});
        CHECK_EQ(wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, sizeof(buf)), 250);
        CHECK(std::memcmp(buf, pattern(250, static_cast<uint8_t>(i)).data(), 250) == 0);
    }
    CHECK_EQ(wsmbt_peek_type(l.base(), WSMBT_C2H), uint8_t{0});
    CHECK_EQ(wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, sizeof(buf)), 0);
    // invalid pushes
    CHECK(!v.push(WSMBT_EVT, buf, 0));
    CHECK(!v.push(WSMBT_PAD, buf, 4));
    CHECK(!v.push(WSMBT_EVT, buf, WSMBT_MAX_PACKET + 1));
    CHECK_EQ(wsmbt_push(l.base(), WSMBT_H2C, WSMBT_CMD, buf, WSMBT_MAX_PACKET + 1), -1);
    // a packet larger than the reader's buffer is dropped, the next one is read
    CHECK(v.push(WSMBT_EVT, buf, 100));
    CHECK(v.push(WSMBT_EVT, buf, 10));
    CHECK_EQ(wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, 50), -1);
    CHECK_EQ(wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, 50), 10);
}

// BtHost::create() on a section as Windows maps it: fresh (QEMU then opens it), and kept after a wsmd restart. The link
// wsmd makes must be the one QEMU's wsm-bt accepts (wsmbt_check), at the production ring size.
void test_open_section() {
    const uint8_t addr[6] = {1, 2, 3, 4, 5, 6};
    const uint64_t need = wsmbt_total_bytes(WSMBT_RING_BYTES);
    const uint64_t region = (need + 4095) / 4096 * 4096;   // VirtualQuery reports whole pages
    std::vector<uint8_t> mem(static_cast<size_t>(region), 0);
    LinkView v;
    CHECK(v.open_section(mem.data(), region, false, addr) == LinkView::Opened::Initialized);
    CHECK(v.valid());
    CHECK_EQ(wsmbt_check(mem.data(), region), WSMBT_RING_BYTES);   // QEMU's realize accepts it
    CHECK_EQ(wsmbt_check(mem.data(), need), WSMBT_RING_BYTES);
    CHECK(std::memcmp(reinterpret_cast<wsmbt_hdr*>(mem.data())->bd_addr, addr, 6) == 0);
    CHECK_EQ(offsetof(wsmbt_hdr, ring), size_t{128});              // the layout QEMU was built with
    // QEMU wrote to it; wsmd restarts and maps the same section (existed): kept, not wiped under QEMU
    const uint8_t cmd[] = {0x03, 0x0C, 0x00};
    CHECK_EQ(wsmbt_push(mem.data(), WSMBT_H2C, WSMBT_CMD, cmd, sizeof(cmd)), 0);
    reinterpret_cast<wsmbt_hdr*>(mem.data())->usb_cmds = 7;
    LinkView again;
    const uint8_t other[6] = {9, 9, 9, 9, 9, 9};
    CHECK(again.open_section(mem.data(), region, true, other) == LinkView::Opened::Kept);
    CHECK_EQ(reinterpret_cast<wsmbt_hdr*>(mem.data())->usb_cmds, 7u);
    CHECK(std::memcmp(reinterpret_cast<wsmbt_hdr*>(mem.data())->bd_addr, addr, 6) == 0);
    uint8_t type = 0;
    std::vector<uint8_t> got;
    CHECK_EQ(again.pop(type, got), 3);                            // the command QEMU queued is still there
    // existed but not a valid link (a crashed wsmd, another version): initialized afresh
    std::vector<uint8_t> junk(static_cast<size_t>(region), 0xA5);
    LinkView j;
    CHECK(j.open_section(junk.data(), region, true, addr) == LinkView::Opened::Initialized);
    CHECK_EQ(wsmbt_check(junk.data(), region), WSMBT_RING_BYTES);
    // too small for the rings: refused (create() then says how big it was)
    LinkView small;
    CHECK(small.open_section(mem.data(), need - 1, false, addr) == LinkView::Opened::Failed);
    CHECK(!small.valid());
    CHECK(small.open_section(nullptr, region, false, addr) == LinkView::Opened::Failed);
}

void test_ring_corruption() {
    Link l;
    LinkView v(l.base(), l.mem.size());
    auto* h = static_cast<wsmbt_hdr*>(l.base());
    uint8_t type = 0;
    std::vector<uint8_t> got;
    const uint8_t cmd[] = {0x03, 0x0C, 0x00};
    // head far beyond the ring: skipped
    h->ring[WSMBT_H2C].head = 1000000;
    CHECK_EQ(v.pop(type, got), -1);
    CHECK_EQ(v.pop(type, got), 0);
    // a record whose length runs past the data written: skipped
    CHECK_EQ(wsmbt_push(l.base(), WSMBT_H2C, WSMBT_CMD, cmd, 3), 0);
    uint8_t* d = wsmbt_ring_data(l.base(), 4096, WSMBT_H2C);
    const uint32_t off = h->ring[WSMBT_H2C].tail & 4095u;
    uint32_t word = 2000u | (1u << 16);
    std::memcpy(d + off, &word, 4);
    CHECK_EQ(v.pop(type, got), -1);
    CHECK_EQ(v.pop(type, got), 0);
    CHECK_EQ(wsmbt_push(l.base(), WSMBT_H2C, WSMBT_CMD, cmd, 3), 0);   // the ring keeps working afterwards
    CHECK_EQ(v.pop(type, got), 3);
    // c2h corruption seen by QEMU's peek: reported, then skipped by pop
    h->ring[WSMBT_C2H].head = h->ring[WSMBT_C2H].tail + 2;
    CHECK_EQ(wsmbt_peek_type(l.base(), WSMBT_C2H), uint8_t{WSMBT_CORRUPT});
    uint8_t buf[16];
    CHECK_EQ(wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, sizeof(buf)), -1);
    CHECK_EQ(wsmbt_peek_type(l.base(), WSMBT_C2H), uint8_t{0});
    // a bad magic or version is not attached
    Link bad;
    static_cast<wsmbt_hdr*>(bad.base())->version = 99;
    CHECK(!LinkView(bad.base(), bad.mem.size()).valid());
    CHECK_EQ(wsmbt_check(bad.base(), bad.mem.size()), 0u);
}

void test_endpoint_staging() {
    Link l;
    LinkView v(l.base(), l.mem.size());
    static btusb_core c;
    btusb_init(&c, l.base());
    CHECK_EQ(btusb_fill(&c), 0u);
    // event, ACL, SCO (dropped), event: the slots take one each, in order per endpoint
    auto e1 = pattern(20, 1), a1 = pattern(70, 2), s1 = pattern(10, 3), e2 = pattern(5, 4);
    CHECK(v.push(WSMBT_EVT, e1.data(), 20));
    CHECK(v.push(WSMBT_ACL, a1.data(), 70));
    CHECK(v.push(WSMBT_SCO, s1.data(), 10));
    CHECK(v.push(WSMBT_EVT, e2.data(), 5));
    CHECK_EQ(btusb_fill(&c), 3u);
    uint8_t out[64];
    // the interrupt endpoint's buffer is 16 bytes here: the event comes in two pieces
    CHECK_EQ(btusb_take(&c.evt, out, 16), 16u);
    CHECK(std::memcmp(out, e1.data(), 16) == 0);
    CHECK_EQ(btusb_take(&c.evt, out, 16), 4u);
    CHECK(std::memcmp(out, e1.data() + 16, 4) == 0);
    CHECK_EQ(btusb_take(&c.evt, out, 16), 0u);   // NAK until the next fill
    CHECK_EQ(btusb_fill(&c), 3u);                // ACL still pending; SCO dropped; e2 staged
    CHECK_EQ(c.dropped_sco, 1u);
    CHECK_EQ(btusb_take(&c.evt, out, 64), 5u);
    CHECK(std::memcmp(out, e2.data(), 5) == 0);
    CHECK_EQ(btusb_take(&c.acl, out, 64), 64u);
    CHECK_EQ(btusb_take(&c.acl, out, 64), 6u);
    CHECK_EQ(btusb_fill(&c), 0u);
    // a pending ACL packet does not block events queued behind it... until the head of the ring is ACL again
    CHECK(v.push(WSMBT_ACL, a1.data(), 70));
    CHECK(v.push(WSMBT_ACL, a1.data(), 70));
    CHECK(v.push(WSMBT_EVT, e2.data(), 5));
    CHECK_EQ(btusb_fill(&c), 2u);                // second ACL waits at the head, the event behind it too
    CHECK_EQ(btusb_take(&c.acl, out, 64) + btusb_take(&c.acl, out, 64), 70u);
    CHECK_EQ(btusb_fill(&c), 3u);
    btusb_reset(&c);                             // USB reset: staged packets are forgotten
    CHECK_EQ(btusb_take(&c.evt, out, 64), 0u);
    CHECK_EQ(btusb_take(&c.acl, out, 64), 0u);
}

void test_threads() {
    Link l(65536);
    LinkView v(l.base(), l.mem.size());
    constexpr int kN = 20000;
    std::atomic<bool> bad{false};
    // QEMU thread pushes h2c with the C helper, wsmd thread pops with C++; and the other way round
    std::thread qemu([&] {
        uint8_t buf[WSMBT_MAX_PACKET], type;
        int sent = 0, recv = 0;
        while (sent < kN || recv < kN) {
            if (sent < kN) {
                const uint32_t n = 3u + static_cast<uint32_t>(sent % 400);
                for (uint32_t i = 0; i < n; i++) buf[i] = static_cast<uint8_t>(sent + i);
                if (wsmbt_push(l.base(), WSMBT_H2C, WSMBT_ACL, buf, n) == 0) sent++;
            }
            int32_t n = wsmbt_pop(l.base(), WSMBT_C2H, &type, buf, sizeof(buf));
            if (n > 0) {
                if (n != 2 + recv % 255 || buf[0] != static_cast<uint8_t>(recv)) bad = true;
                recv++;
            } else if (n < 0) {
                bad = true;
            }
        }
    });
    std::vector<uint8_t> got;
    uint8_t type;
    int sent = 0, recv = 0;
    while (sent < kN || recv < kN) {
        if (sent < kN) {
            std::vector<uint8_t> p(2u + static_cast<uint32_t>(sent % 255), static_cast<uint8_t>(sent));
            if (v.push(WSMBT_EVT, p.data(), static_cast<uint32_t>(p.size()))) sent++;
        }
        int32_t n = v.pop(type, got);
        if (n > 0) {
            if (n != 3 + recv % 400 || got[0] != static_cast<uint8_t>(recv) || got[static_cast<size_t>(n) - 1] != static_cast<uint8_t>(recv + n - 1))
                bad = true;
            recv++;
        } else if (n < 0) {
            bad = true;
        }
    }
    qemu.join();
    CHECK(!bad);
}

} // namespace

int main() {
    test_commands_and_requests();
    test_dfu_and_setup_words();
    test_acl_reassembly();
    test_ring_c_and_cpp();
    test_open_section();
    test_ring_corruption();
    test_endpoint_staging();
    test_threads();
    return finish("wsm_bt_guest_tests");
}
