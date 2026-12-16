// wsm_bt_tests.cpp - wsmd's Bluetooth controller emulator (src/wsm-runtime/include/wsm/devices/bluetooth/): the HCI
// commands macOS sends to bring a controller up, the Classic stub, LE scanning, LE connections, L2CAP and the GATT proxy
// (ATT server). A fake backend stands in for Windows' WinRT. Runs on Linux (tests/bus/run.sh) and in the Windows CTest.
#include <algorithm>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "test_util.hpp"
#include "wsm/devices/bluetooth/att_server.hpp"
#include "wsm/devices/bluetooth/ble_backend.hpp"
#include "wsm/devices/bluetooth/bt_config.hpp"
#include "wsm/devices/bluetooth/hci.hpp"
#include "wsm/devices/bluetooth/hci_controller.hpp"

using namespace wsm::devices::bt;
using Bytes = std::vector<uint8_t>;

namespace {

struct FakeBackend : BleBackend {
    struct Call {
        std::string what;
        uint64_t token = 0;
        uint32_t req = 0, ref = 0;
        Bytes value;
        bool flag = false;
        Address addr;
    };
    std::deque<Call> calls;
    bool scanning = false, active = false;
    void scan(bool on, bool act) override {
        scanning = on;
        active = act;
        calls.push_back({"scan", 0, 0, 0, {}, on, {}});
    }
    void connect(uint64_t token, const Address& a) override { calls.push_back({"connect", token, 0, 0, {}, false, a}); }
    void disconnect(uint64_t token) override { calls.push_back({"disconnect", token, 0, 0, {}, false, {}}); }
    void read(uint64_t token, uint32_t req, uint32_t ref) override { calls.push_back({"read", token, req, ref, {}, false, {}}); }
    void write(uint64_t token, uint32_t req, uint32_t ref, Bytes v, bool with_response) override {
        calls.push_back({"write", token, req, ref, std::move(v), with_response, {}});
    }
    void subscribe(uint64_t token, uint32_t req, uint32_t ref, uint16_t cccd) override {
        calls.push_back({"subscribe", token, req, ref, {static_cast<uint8_t>(cccd)}, false, {}});
    }
    const Call* last(const std::string& what) const {
        for (auto it = calls.rbegin(); it != calls.rend(); ++it)
            if (it->what == what) return &*it;
        return nullptr;
    }
};

struct Rig {
    FakeBackend be;
    Controller c;
    uint64_t now = 1000;
    explicit Rig(ControllerConfig cfg = {}) : c(cfg, be) {}

    std::vector<hci::Packet> drain() {
        std::vector<hci::Packet> v(c.out().begin(), c.out().end());
        c.out().clear();
        return v;
    }
    std::vector<hci::Packet> cmd(uint16_t opcode, const Bytes& params = {}) {
        Bytes p = {static_cast<uint8_t>(opcode), static_cast<uint8_t>(opcode >> 8), static_cast<uint8_t>(params.size())};
        p.insert(p.end(), params.begin(), params.end());
        c.from_host(hci::kCommandPacket, p, now);
        return drain();
    }
    // Return parameters of the Command Complete for `opcode` (status first), or empty with a failure.
    Bytes cc(uint16_t opcode, const Bytes& params = {}) {
        auto evs = cmd(opcode, params);
        for (auto& e : evs)
            if (e.type == hci::kEventPacket && e.data[0] == hci::kEvCommandComplete && e.data.size() >= 6 &&
                (e.data[3] | e.data[4] << 8) == opcode) {
                CHECK_EQ(size_t(e.data[1]) + 2, e.data.size());
                CHECK_EQ(e.data[2], uint8_t{1});
                return Bytes(e.data.begin() + 5, e.data.end());
            }
        CHECK(!"no Command Complete");
        return {};
    }
    // Status of the Command Status for `opcode`; 0xFF if none.
    uint8_t cs(uint16_t opcode, const Bytes& params = {}, std::vector<hci::Packet>* rest = nullptr) {
        auto evs = cmd(opcode, params);
        uint8_t st = 0xFF;
        for (auto& e : evs) {
            if (e.data[0] == hci::kEvCommandStatus && (e.data[4] | e.data[5] << 8) == opcode) st = e.data[2];
            else if (rest) rest->push_back(e);
        }
        return st;
    }
    std::vector<hci::Packet> advance(uint64_t ms) {
        now += ms;
        c.tick(now);
        return drain();
    }
    void enable_le_events() {
        CHECK_EQ(cc(hci::kSetEventMask, {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x20})[0], uint8_t{0});   // + LE meta
        CHECK_EQ(cc(hci::kLeSetEventMask, {0xFF, 0x0F, 0, 0, 0, 0, 0, 0})[0], uint8_t{0});
    }
};


// ---------------------------------------------------------------------------------------------------------------- stage 1

void test_init_sequence() {
    ControllerConfig cfg;
    cfg.bd_addr = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    Rig t(cfg);
    // what a host stack sends first (Linux btusb/bluetoothd order; macOS asks the same things)
    CHECK(t.cc(hci::kReset) == Bytes{0});
    Bytes v = t.cc(hci::kReadLocalVersion);
    CHECK_EQ(v.size(), size_t{9});
    CHECK_EQ(v[1], uint8_t{6});                              // HCI 4.0
    CHECK_EQ(uint16_t(v[5] | v[6] << 8), uint16_t{15});      // Broadcom
    CHECK_EQ(uint16_t(v[7] | v[8] << 8), uint16_t{0x220E});
    Bytes a = t.cc(hci::kReadBdAddr);
    CHECK(a == (Bytes{0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66}));
    Bytes f = t.cc(hci::kReadLocalFeatures);
    CHECK_EQ(f.size(), size_t{9});
    CHECK(f[1 + 4] & 0x40);                                  // bit 38: LE supported
    CHECK(!(f[1 + 4] & 0x20));                               // bit 37: BR/EDR not supported is clear (Classic stub)
    Bytes ext = t.cc(hci::kReadLocalExtFeatures, {1});
    CHECK_EQ(ext[1], uint8_t{1});
    CHECK_EQ(ext[2], uint8_t{2});                            // max page
    CHECK_EQ(ext[3], uint8_t{0});                            // host features: nothing yet
    CHECK_EQ(t.cc(hci::kWriteLeHostSupport, {1, 0})[0], uint8_t{0});
    CHECK_EQ(t.cc(hci::kWriteSimplePairingMode, {1})[0], uint8_t{0});
    CHECK_EQ(t.cc(hci::kReadLocalExtFeatures, {1})[3], uint8_t{3});   // SSP + LE host
    CHECK_EQ(t.cc(hci::kReadLocalExtFeatures, {3})[0], hci::kInvalidParams);
    Bytes b = t.cc(hci::kReadBufferSize);
    CHECK_EQ(uint16_t(b[1] | b[2] << 8), uint16_t{1021});
    CHECK(t.cc(hci::kLeReadBufferSize) == (Bytes{0, 0, 0, 0}));   // LE shares the ACL buffers
    Bytes cmds = t.cc(hci::kReadLocalCommands);
    CHECK_EQ(cmds.size(), size_t{65});
    CHECK(cmds[1 + 5] & 0x80);                               // Reset
    CHECK(cmds[1 + 14] & 0x08);                              // Read Local Version
    CHECK(cmds[1 + 15] & 0x02);                              // Read BD_ADDR
    CHECK(cmds[1 + 26] & 0x08);                              // LE Set Scan Enable
    CHECK(cmds[1 + 26] & 0x10);                              // LE Create Connection
    CHECK(cmds[1 + 0] & 0x01);                               // Inquiry (Classic stub)
    // every listed command is one the controller answers (never Unknown HCI Command)
    for (const auto& cb : hci::kCommandBits) {
        Rig u;
        auto evs = u.cmd(cb.opcode, Bytes(16, 0));
        for (auto& e : evs)
            if (e.data[0] == hci::kEvCommandComplete && (e.data[3] | e.data[4] << 8) == cb.opcode) CHECK(e.data[5] != hci::kUnknownCommand);
        CHECK_EQ(u.c.stats().unknown_commands, uint64_t{0});
    }
    CHECK_EQ(t.cc(hci::kLeReadLocalFeatures).size(), size_t{9});
    CHECK_EQ(t.cc(hci::kLeReadSupportedStates).size(), size_t{9});
    CHECK_EQ(t.cc(hci::kLeReadAcceptListSize)[1], uint8_t{32});
}

void test_unknown_and_malformed() {
    Rig t;
    // a vendor command the emulator does not know: Unknown HCI Command, remembered for diagnostics
    CHECK_EQ(t.cc(hci::op(0x3F, 0x3B))[0], hci::kUnknownCommand);
    CHECK_EQ(t.cc(hci::op(0x3F, 0x3B))[0], hci::kUnknownCommand);
    CHECK_EQ(t.c.stats().unknown_commands, uint64_t{2});
    CHECK_EQ(t.c.stats().unknown_opcodes.size(), size_t{1});
    // a command whose length byte is wrong is ignored (no event at all)
    const Bytes bad = {0x03, 0x0C, 0x05, 0x00};
    t.c.from_host(hci::kCommandPacket, bad, t.now);
    CHECK(t.drain().empty());
    // truncated parameters are not read past the end
    CHECK_EQ(t.cc(hci::kSetEventMask, {1, 2})[0], hci::kInvalidParams);
}

void test_names_and_settings() {
    Rig t;
    Bytes name(248, 0);
    std::memcpy(name.data(), "Tester's Mac", 12);
    CHECK_EQ(t.cc(hci::kWriteLocalName, name)[0], uint8_t{0});
    Bytes back = t.cc(hci::kReadLocalName);
    CHECK_EQ(back.size(), size_t{249});
    CHECK(std::string(back.begin() + 1, back.begin() + 13) == "Tester's Mac");
    CHECK_EQ(back[13], uint8_t{0});
    CHECK_EQ(t.cc(hci::kWriteClassOfDevice, {0x0C, 0x01, 0x38})[0], uint8_t{0});
    CHECK(t.cc(hci::kReadClassOfDevice) == (Bytes{0, 0x0C, 0x01, 0x38}));
    CHECK_EQ(t.cc(hci::kWriteScanEnable, {3})[0], uint8_t{0});
    CHECK(t.cc(hci::kReadScanEnable) == (Bytes{0, 3}));
    t.cc(hci::kReset);   // reset restores the defaults
    CHECK(t.cc(hci::kReadScanEnable) == (Bytes{0, 0}));
    back = t.cc(hci::kReadLocalName);
    CHECK(std::string(back.begin() + 1, back.begin() + 14) == "WSM Bluetooth");
}

void test_classic_stub() {
    Rig t;
    // inquiry: accepted, completes after its length with no result
    std::vector<hci::Packet> rest;
    CHECK_EQ(t.cs(hci::kInquiry, {0x33, 0x8B, 0x9E, 4, 0}, &rest), uint8_t{0});
    CHECK(rest.empty());
    CHECK(t.advance(4000).empty());
    auto evs = t.advance(1200);   // 4 x 1.28 s
    CHECK_EQ(evs.size(), size_t{1});
    CHECK(evs.size() == 1 && evs[0].data == (Bytes{hci::kEvInquiryComplete, 1, 0}));
    // cancelled inquiry: no Inquiry Complete
    CHECK_EQ(t.cs(hci::kInquiry, {0x33, 0x8B, 0x9E, 2, 0}), uint8_t{0});
    CHECK_EQ(t.cc(hci::kInquiryCancel)[0], uint8_t{0});
    CHECK(t.advance(5000).empty());
    // paging a Classic device: Page Timeout
    CHECK_EQ(t.cs(hci::kCreateConnection, {1, 2, 3, 4, 5, 6, 0x18, 0xCC, 1, 0, 0, 0, 1}), uint8_t{0});
    evs = t.advance(6000);
    CHECK_EQ(evs.size(), size_t{1});
    CHECK(evs.size() == 1 && evs[0].data[0] == hci::kEvConnectionComplete && evs[0].data[2] == hci::kPageTimeout);
    CHECK_EQ(t.cs(hci::kRemoteNameRequest, {1, 2, 3, 4, 5, 6, 1, 0, 0, 0}), uint8_t{0});
    evs = t.advance(1000);
    CHECK(evs.size() == 1 && evs[0].data[0] == hci::kEvRemoteNameComplete && evs[0].data[1] == 255);
    // an LE-only controller does not know Classic commands
    ControllerConfig le;
    le.classic_stub = false;
    Rig u(le);
    CHECK_EQ(u.cc(hci::kInquiry, {0x33, 0x8B, 0x9E, 4, 0})[0], hci::kUnknownCommand);
    CHECK(!(u.cc(hci::kReadLocalCommands)[1] & 0x01));
    CHECK(u.cc(hci::kReadLocalFeatures)[1 + 4] & 0x20);   // BR/EDR not supported
}

void test_event_masks() {
    Rig t;
    // Inquiry Complete is masked off: the timer fires, nothing is sent
    CHECK_EQ(t.cc(hci::kSetEventMask, {0xFE, 0, 0, 0, 0, 0, 0, 0})[0], uint8_t{0});
    CHECK_EQ(t.cs(hci::kInquiry, {0x33, 0x8B, 0x9E, 1, 0}), uint8_t{0});   // Command Status is never masked
    CHECK(t.advance(2000).empty());
}

void test_le_encrypt_and_rand() {
    // FIPS-197 appendix C.1
    std::array<uint8_t, 16> key{}, pt{};
    for (size_t i = 0; i < 16; i++) {
        key[i] = static_cast<uint8_t>(i);
        pt[i] = static_cast<uint8_t>(i * 0x11);
    }
    const std::array<uint8_t, 16> want = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    CHECK(hci::aes128_encrypt(key, pt) == want);
    // FIPS-197 appendix B
    const std::array<uint8_t, 16> k2 = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    const std::array<uint8_t, 16> p2 = {0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d, 0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07, 0x34};
    const std::array<uint8_t, 16> c2 = {0x39, 0x25, 0x84, 0x1d, 0x02, 0xdc, 0x09, 0xfb, 0xdc, 0x11, 0x85, 0x97, 0x19, 0x6a, 0x0b, 0x32};
    CHECK(hci::aes128_encrypt(k2, p2) == c2);
    // through HCI: both operands and the result are little endian
    Rig t;
    Bytes params(key.rbegin(), key.rend());
    params.insert(params.end(), pt.rbegin(), pt.rend());
    Bytes r = t.cc(hci::kLeEncrypt, params);
    CHECK_EQ(r.size(), size_t{17});
    CHECK(Bytes(r.begin() + 1, r.end()) == Bytes(want.rbegin(), want.rend()));
    Bytes r1 = t.cc(hci::kLeRand), r2 = t.cc(hci::kLeRand);
    CHECK_EQ(r1.size(), size_t{9});
    CHECK(r1 != r2);
}

void test_uuid() {
    const uint8_t d4[8] = {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb};
    Uuid hr = Uuid::from_guid(0x0000180D, 0x0000, 0x1000, d4);
    CHECK(hr.is16());
    CHECK(hr.is(0x180D));
    CHECK(hr == Uuid::from16(0x180D));
    CHECK(hr.wire() == (Bytes{0x0D, 0x18}));
    CHECK(hr.str() == "0000180d-0000-1000-8000-00805f9b34fb");
    const uint8_t d4b[8] = {0xE0, 0xA9, 0xE5, 0x0E, 0x24, 0xDC, 0xCA, 0x9E};
    Uuid nus = Uuid::from_guid(0x6E400001, 0xB5A3, 0xF393, d4b);   // Nordic UART service
    CHECK(!nus.is16());
    CHECK(nus.str() == "6e400001-b5a3-f393-e0a9-e50e24dcca9e");
    CHECK_EQ(nus.le[0], uint8_t{0x9E});
    CHECK_EQ(nus.le[15], uint8_t{0x6E});
    CHECK_EQ(nus.wire().size(), size_t{16});
    Uuid w;
    CHECK(Uuid::from_wire(nus.le.data(), 16, w) && w == nus);
    CHECK(!Uuid::from_wire(nus.le.data(), 4, w));
}

// ---------------------------------------------------------------------------------------------------------------- stage 2

Advertisement adv(uint64_t addr, uint8_t type, int8_t rssi, Bytes data, uint8_t addr_type = 1) {
    Advertisement a;
    a.addr = {addr, addr_type};
    a.adv_type = type;
    a.rssi = rssi;
    a.data = std::move(data);
    return a;
}

void test_le_scan() {
    Rig t;
    t.enable_le_events();
    const Bytes flags_name = {0x02, 0x01, 0x06, 0x05, 0x09, 'B', 'e', 'a', 't'};
    // not scanning: nothing reaches macOS, Windows is not asked to scan
    t.c.on_advertisement(adv(0xC0FFEE123456, 0, -60, flags_name), t.now);
    CHECK(t.drain().empty());
    CHECK(!t.be.scanning);
    // active scan with duplicate filtering
    CHECK_EQ(t.cc(hci::kLeSetScanParams, {1, 0x10, 0, 0x10, 0, 0, 0})[0], uint8_t{0});
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {1, 1})[0], uint8_t{0});
    CHECK(t.be.scanning && t.be.active);
    CHECK(t.c.scanning());
    CHECK_EQ(t.cc(hci::kLeSetScanParams, {0, 0x10, 0, 0x10, 0, 0, 0})[0], hci::kDisallowed);   // not while scanning
    t.c.on_advertisement(adv(0xC0FFEE123456, 0, -60, flags_name), t.now);
    auto evs = t.drain();
    CHECK_EQ(evs.size(), size_t{1});
    if (evs.size() == 1) {
        const Bytes& e = evs[0].data;
        // 3E len | 02 | 1 report | type | addr type | addr(6) | len | data | rssi
        CHECK_EQ(e[0], hci::kEvLeMeta);
        CHECK_EQ(size_t(e[1]) + 2, e.size());
        CHECK_EQ(e[2], hci::kLeAdvertisingReport);
        CHECK_EQ(e[3], uint8_t{1});
        CHECK_EQ(e[4], uint8_t{0});
        CHECK_EQ(e[5], uint8_t{1});
        CHECK((Bytes(e.begin() + 6, e.begin() + 12) == Bytes{0x56, 0x34, 0x12, 0xEE, 0xFF, 0xC0}));
        CHECK_EQ(e[12], uint8_t{9});
        CHECK((Bytes(e.begin() + 13, e.begin() + 22) == flags_name));
        CHECK_EQ(static_cast<int8_t>(e[22]), int8_t{-60});
    }
    t.c.on_advertisement(adv(0xC0FFEE123456, 0, -61, flags_name), t.now);   // duplicate: filtered
    CHECK(t.drain().empty());
    t.c.on_advertisement(adv(0xC0FFEE123456, 4, -61, {0x03, 0x03, 0x0D, 0x18}), t.now);   // its scan response: new
    CHECK_EQ(t.drain().size(), size_t{1});
    t.c.on_advertisement(adv(0xC0FFEE123456, 0, -61, flags_name, 0), t.now);   // same value, public address: new
    CHECK_EQ(t.drain().size(), size_t{1});
    t.c.on_advertisement(adv(0x1, 7, -61, flags_name), t.now);   // a type a 4.0 controller cannot report
    CHECK(t.drain().empty());
    // a new scan clears the duplicate filter
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {0, 0})[0], uint8_t{0});
    CHECK(!t.be.scanning);
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {1, 0})[0], uint8_t{0});
    CHECK(t.be.scanning && t.be.active);
    for (int i = 0; i < 3; i++) t.c.on_advertisement(adv(0xC0FFEE123456, 0, -60, flags_name), t.now);
    CHECK_EQ(t.drain().size(), size_t{3});   // no filtering asked: every advertisement
    CHECK_EQ(t.c.stats().adv_reports, uint64_t{6});
    // passive scan: no scan responses, and Windows scans passively too
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {0, 0})[0], uint8_t{0});
    CHECK_EQ(t.cc(hci::kLeSetScanParams, {0, 0x10, 0, 0x10, 0, 0, 0})[0], uint8_t{0});
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {1, 0})[0], uint8_t{0});
    CHECK(t.be.scanning && !t.be.active);
    t.c.on_advertisement(adv(0xC0FFEE123456, 4, -61, {0x03, 0x03, 0x0D, 0x18}), t.now);
    CHECK(t.drain().empty());
    // Reset stops Windows' scan
    t.cc(hci::kReset);
    CHECK(!t.be.scanning);
    CHECK(!t.c.scanning());
}

void test_adv_masks_and_truncation() {
    Rig t;
    // LE meta event not enabled (the default mask): scanning works but nothing is reported
    CHECK_EQ(t.cc(hci::kLeSetScanEnable, {1, 0})[0], uint8_t{0});
    t.c.on_advertisement(adv(0x10, 0, -50, {0x02, 0x01, 0x06}), t.now);
    CHECK(t.drain().empty());
    t.enable_le_events();
    // extended-advertising-sized data from Windows: whole AD structures up to 31 bytes
    Bytes big = {0x02, 0x01, 0x06};
    Bytes name(1 + 1 + 20, 'x');
    name[0] = 21;
    name[1] = 0x09;
    big.insert(big.end(), name.begin(), name.end());   // 3 + 22 = 25
    big.insert(big.end(), {0x09, 0xFF, 1, 2, 3, 4, 5, 6, 7, 8});   // would make 35: dropped
    t.c.on_advertisement(adv(0x10, 0, -50, big), t.now);
    auto evs = t.drain();
    CHECK_EQ(evs.size(), size_t{1});
    if (evs.size() == 1) CHECK_EQ(evs[0].data[12], uint8_t{25});
    // malformed data (a length running past the end) keeps what was valid before it
    t.c.on_advertisement(adv(0x11, 0, -50, {0x02, 0x01, 0x06, 0x09, 0x09, 'a'}), t.now);
    evs = t.drain();
    if (evs.size() == 1) CHECK_EQ(evs[0].data[12], uint8_t{3});
    // the LE event mask can turn the reports off
    CHECK_EQ(t.cc(hci::kLeSetEventMask, {0x01, 0, 0, 0, 0, 0, 0, 0})[0], uint8_t{0});
    t.c.on_advertisement(adv(0x12, 0, -50, {}), t.now);
    CHECK(t.drain().empty());
}

// ---------------------------------------------------------------------------------------------------------------- stage 3

// A heart-rate sensor as Windows would describe it: Generic Access (device name), Heart Rate (measurement: notify,
// without a CCCD in Windows' list; control point: write), and a 128-bit vendor service (read/write/indicate + CCCD +
// user description).
GattTree sample_tree() {
    const uint8_t d4[8] = {0xE0, 0xA9, 0xE5, 0x0E, 0x24, 0xDC, 0xCA, 0x9E};
    GattTree t;
    t.push_back({Uuid::from16(0x1800), true, {{Uuid::from16(0x2A00), 0x02, 1, {}}}});
    t.push_back({Uuid::from16(0x180D), true, {{Uuid::from16(0x2A37), 0x10, 2, {}}, {Uuid::from16(0x2A39), 0x08, 3, {}}}});
    t.push_back({Uuid::from_guid(0x6E400001, 0xB5A3, 0xF393, d4), true,
                 {{Uuid::from_guid(0x6E400002, 0xB5A3, 0xF393, d4), 0x2E, 4,
                   {{Uuid::from16(0x2902), 100}, {Uuid::from16(0x2901), 101}}}}});
    return t;
}

void test_att_layout() {
    att::Server s(sample_tree());
    const auto& a = s.attrs();
    // 1 svc, 2 decl, 3 value | 4 svc, 5 decl, 6 value, 7 CCCD (added), 8 decl, 9 value | 10 svc, 11 decl, 12 value,
    // 13 CCCD, 14 user description
    CHECK_EQ(a.size(), size_t{14});
    if (a.size() != 14) return;
    for (size_t i = 0; i < a.size(); i++) CHECK_EQ(a[i].handle, uint16_t(i + 1));
    CHECK(a[0].kind == att::Kind::Service && a[0].end == 3);
    CHECK(a[3].kind == att::Kind::Service && a[3].end == 9);
    CHECK(a[9].kind == att::Kind::Service && a[9].end == 14);
    CHECK((a[4].value == Bytes{0x10, 6, 0, 0x37, 0x2A}));
    CHECK(a[6].kind == att::Kind::Cccd && a[6].value_handle == 6 && a[6].ref == 2);
    CHECK(a[12].kind == att::Kind::Cccd && a[12].value_handle == 12);
    CHECK(a[13].kind == att::Kind::Descriptor && a[13].ref == 101);
    CHECK_EQ(a[10].value.size(), size_t{19});   // props, handle, 128-bit UUID
    // the same database always gets the same handles
    att::Server s2(sample_tree());
    CHECK_EQ(s2.attrs().size(), a.size());
    CHECK(s2.attrs()[11].type == a[11].type);
}

// macOS-side helpers: ATT over L2CAP over ACL
struct Central {
    Rig& t;
    uint16_t handle = 0;
    Bytes acl_frame(uint16_t cid, const Bytes& pdu, uint16_t pb = 0) {
        Bytes l2 = {static_cast<uint8_t>(pdu.size()), static_cast<uint8_t>(pdu.size() >> 8), static_cast<uint8_t>(cid),
                    static_cast<uint8_t>(cid >> 8)};
        l2.insert(l2.end(), pdu.begin(), pdu.end());
        const uint16_t h = static_cast<uint16_t>(handle | pb << 12);
        Bytes a = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(l2.size()), static_cast<uint8_t>(l2.size() >> 8)};
        a.insert(a.end(), l2.begin(), l2.end());
        return a;
    }
    // Sends one PDU on `cid`; returns the PDUs the controller sent back on the same CID (and checks NOCP).
    std::vector<Bytes> send(uint16_t cid, const Bytes& pdu) {
        t.c.from_host(hci::kAclPacket, acl_frame(cid, pdu), t.now);
        return collect(cid, true);
    }
    std::vector<Bytes> collect(uint16_t cid, bool expect_nocp = false) {
        std::vector<Bytes> got;
        bool nocp = false;
        for (auto& p : t.drain()) {
            if (p.type == hci::kEventPacket && p.data[0] == hci::kEvNumCompletedPackets) {
                CHECK((p.data == Bytes{hci::kEvNumCompletedPackets, 5, 1, static_cast<uint8_t>(handle), static_cast<uint8_t>(handle >> 8), 1, 0}));
                nocp = true;
            } else if (p.type == hci::kAclPacket) {
                CHECK_EQ(uint16_t((p.data[0] | p.data[1] << 8) & 0x0FFF), handle);
                CHECK_EQ(uint16_t((p.data[0] | p.data[1] << 8) >> 12), uint16_t{2});   // first, flushable
                CHECK_EQ(size_t(p.data[2] | p.data[3] << 8) + 4, p.data.size());
                CHECK_EQ(size_t(p.data[4] | p.data[5] << 8) + 8, p.data.size());
                if ((p.data[6] | p.data[7] << 8) == cid) got.emplace_back(p.data.begin() + 8, p.data.end());
            }
        }
        if (expect_nocp) CHECK(nocp);
        return got;
    }
    Bytes att(const Bytes& pdu) {
        auto r = send(4, pdu);
        CHECK_EQ(r.size(), size_t{1});
        return r.empty() ? Bytes{} : r[0];
    }
};

Bytes le_create(uint8_t policy, uint64_t addr, uint8_t type) {
    hci::Writer w;
    w.u16(0x60).u16(0x30).u8(policy).u8(type).u48(addr).u8(0).u16(0x18).u16(0x28).u16(0).u16(0x2A).u16(0).u16(0);
    return w.b;
}

// Connects to `addr` directly and returns the handle macOS was given.
uint16_t connect(Rig& t, uint64_t addr, GattTree tree = sample_tree()) {
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(0, addr, 1)), uint8_t{0});
    const auto* call = t.be.last("connect");
    CHECK(call && call->addr.value == addr && call->addr.type == 1);
    if (!call) return 0;
    t.c.on_connected(call->token, 0, tree, t.now);
    auto evs = t.drain();
    CHECK_EQ(evs.size(), size_t{1});
    if (evs.size() != 1) return 0;
    const Bytes& e = evs[0].data;
    CHECK_EQ(e[2], hci::kLeConnectionComplete);
    CHECK_EQ(e[3], uint8_t{0});                    // status
    CHECK_EQ(e[6], uint8_t{0});                    // role: central
    CHECK_EQ(e[7], uint8_t{1});                    // peer address type
    CHECK_EQ(uint16_t(e[14] | e[15] << 8), uint16_t{0x28});   // interval: macOS's max
    return static_cast<uint16_t>(e[4] | e[5] << 8);
}

void test_connect_direct() {
    Rig t;
    t.enable_le_events();
    // Windows fails the first attempt (device out of range): nothing for macOS, another try 2 s later
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(0, 0xA1B2C3D4E5F6, 1)), uint8_t{0});
    CHECK(t.c.initiating());
    auto first = *t.be.last("connect");
    t.c.on_connected(first.token, hci::kConnectionFailedEstablish, {}, t.now);
    CHECK(t.drain().empty());
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(0, 0x1, 1)), hci::kDisallowed);   // one at a time
    t.advance(2100);
    auto second = *t.be.last("connect");
    CHECK(second.token != first.token);
    CHECK(second.addr.value == 0xA1B2C3D4E5F6);
    // a late success of the failed attempt is ignored; the new one connects
    t.c.on_connected(second.token, 0, sample_tree(), t.now);
    auto evs = t.drain();
    CHECK(evs.size() == 1 && evs[0].data[2] == hci::kLeConnectionComplete && evs[0].data[3] == 0);
    CHECK(!t.c.initiating());
    CHECK_EQ(t.c.connection_count(), size_t{1});
    const uint16_t h = static_cast<uint16_t>(evs[0].data[4] | evs[0].data[5] << 8);
    CHECK(h >= 0x40 && h < 0x0F00);
    // already connected to it
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(0, 0xA1B2C3D4E5F6, 1)), hci::kConnectionExists);
    // link parameters macOS asks about
    std::vector<hci::Packet> rest;
    CHECK_EQ(t.cs(hci::kLeReadRemoteFeatures, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)}, &rest), uint8_t{0});
    CHECK(rest.size() == 1 && rest[0].data[2] == hci::kLeRemoteFeaturesComplete);
    rest.clear();
    CHECK_EQ(t.cs(hci::kReadRemoteVersion, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)}, &rest), uint8_t{0});
    CHECK(rest.size() == 1 && rest[0].data[0] == hci::kEvRemoteVersionComplete);
    rest.clear();
    CHECK_EQ(t.cs(hci::kLeConnectionUpdate, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 6, 0, 12, 0, 0, 0, 0x48, 0, 0, 0, 0, 0}, &rest), uint8_t{0});
    CHECK(rest.size() == 1 && rest[0].data[2] == hci::kLeConnectionUpdateComplete && rest[0].data[6] == 12);
    Bytes rssi = t.cc(hci::kReadRssi, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)});
    CHECK(rssi.size() == 4 && rssi[0] == 0);
    CHECK_EQ(t.cc(hci::kReadRssi, {0x99, 0x0E})[0], hci::kUnknownConnection);
    // macOS disconnects: Windows closes, macOS gets Disconnection Complete
    rest.clear();
    CHECK_EQ(t.cs(hci::kDisconnect, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 0x13}, &rest), uint8_t{0});
    CHECK(rest.size() == 1 && rest[0].data[0] == hci::kEvDisconnectionComplete && rest[0].data[5] == hci::kLocalHostTerminated);
    CHECK(t.be.last("disconnect") && t.be.last("disconnect")->token == second.token);
    CHECK_EQ(t.c.connection_count(), size_t{0});
    CHECK_EQ(t.cs(hci::kDisconnect, {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 0x13}), hci::kUnknownConnection);
}

void test_connect_accept_list_and_cancel() {
    Rig t;
    t.enable_le_events();
    const Address dev{0x112233445566, 1};
    CHECK_EQ(t.cc(hci::kLeAddToAcceptList, {1, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11})[0], uint8_t{0});
    // accept-list initiation: Windows scans for it (macOS itself is not scanning), nothing is reported to macOS
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(1, 0, 0)), uint8_t{0});
    CHECK(t.be.scanning && !t.be.active);
    CHECK(!t.be.last("connect"));
    t.c.on_advertisement(adv(0x999, 0, -40, {}), t.now);             // not listed
    t.c.on_advertisement(adv(dev.value, 3, -40, {}), t.now);         // listed, but not connectable
    CHECK(!t.be.last("connect"));
    CHECK(t.drain().empty());
    t.c.on_advertisement(adv(dev.value, 0, -40, {}), t.now);
    const auto* call = t.be.last("connect");
    CHECK(call && call->addr == dev);
    if (!call) return;
    const uint64_t first = call->token;
    CHECK(!t.be.scanning);                                           // attempt running: no need to scan
    t.c.on_connected(first, 0, {}, t.now);
    auto evs = t.drain();
    CHECK(evs.size() == 1 && evs[0].data[3] == 0);
    // cancelled initiation: Command Complete, then LE Connection Complete with Unknown Connection Identifier
    CHECK_EQ(t.cs(hci::kLeCreateConnection, le_create(0, 0x777, 0)), uint8_t{0});
    const uint64_t token = t.be.last("connect")->token;
    auto out = t.cmd(hci::kLeCreateConnectionCancel);
    CHECK_EQ(out.size(), size_t{2});
    if (out.size() == 2) {
        CHECK(out[0].data[0] == hci::kEvCommandComplete && out[0].data[5] == 0);
        CHECK(out[1].data[2] == hci::kLeConnectionComplete && out[1].data[3] == hci::kUnknownConnection);
    }
    CHECK(t.be.last("disconnect") && t.be.last("disconnect")->token == token);
    // Windows' attempt succeeds anyway, later: closed again, macOS hears nothing
    t.c.on_connected(token, 0, {}, t.now);
    CHECK(t.drain().empty());
    CHECK_EQ(t.c.connection_count(), size_t{1});
    CHECK_EQ(t.cc(hci::kLeCreateConnectionCancel)[0], hci::kDisallowed);   // nothing to cancel
    // Windows drops the link: macOS is told
    t.c.on_disconnected(first, hci::kConnectionTimeout, t.now);
    evs = t.drain();
    CHECK(evs.size() == 1 && evs[0].data[0] == hci::kEvDisconnectionComplete && evs[0].data[5] == hci::kConnectionTimeout);
    // HCI Reset closes everything at Windows
    connect(t, 0xABC);
    t.be.calls.clear();
    t.cc(hci::kReset);
    CHECK(t.be.last("disconnect"));
    CHECK_EQ(t.c.connection_count(), size_t{0});
}

void test_gatt_discovery() {
    Rig t;
    t.enable_le_events();
    Central m{t, connect(t, 0xC0FFEE)};
    // MTU
    CHECK((m.att({att::kMtuReq, 0x00, 0x02}) == Bytes{att::kMtuRsp, 247, 0}));   // macOS offers 512, gets 247
    // primary services: 16-bit ones first, then the 128-bit one in the next request (one length per response)
    Bytes r = m.att({att::kReadByGroupReq, 1, 0, 0xFF, 0xFF, 0x00, 0x28});
    CHECK((r == Bytes{att::kReadByGroupRsp, 6, 1, 0, 3, 0, 0x00, 0x18, 4, 0, 9, 0, 0x0D, 0x18}));
    r = m.att({att::kReadByGroupReq, 10, 0, 0xFF, 0xFF, 0x00, 0x28});
    CHECK(r.size() == 2 + 20 && r[1] == 20 && r[2] == 10 && r[4] == 14 && r[6] == 0x9E);
    CHECK((m.att({att::kReadByGroupReq, 15, 0, 0xFF, 0xFF, 0x00, 0x28}) == Bytes{att::kErrorRsp, att::kReadByGroupReq, 15, 0, att::kAttributeNotFound}));
    CHECK((m.att({att::kReadByGroupReq, 1, 0, 0xFF, 0xFF, 0x03, 0x28}) == Bytes{att::kErrorRsp, att::kReadByGroupReq, 1, 0, att::kUnsupportedGroupType}));
    CHECK((m.att({att::kReadByGroupReq, 5, 0, 1, 0, 0x00, 0x28}) == Bytes{att::kErrorRsp, att::kReadByGroupReq, 5, 0, att::kInvalidHandle}));
    // a service by UUID
    CHECK((m.att({att::kFindByTypeReq, 1, 0, 0xFF, 0xFF, 0x00, 0x28, 0x0D, 0x18}) == Bytes{att::kFindByTypeRsp, 4, 0, 9, 0}));
    // characteristics of Heart Rate
    r = m.att({att::kReadByTypeReq, 4, 0, 9, 0, 0x03, 0x28});
    CHECK((r == Bytes{att::kReadByTypeRsp, 7, 5, 0, 0x10, 6, 0, 0x37, 0x2A, 8, 0, 0x08, 9, 0, 0x39, 0x2A}));
    // descriptors of the measurement: the CCCD Windows did not list
    r = m.att({att::kFindInfoReq, 7, 0, 7, 0});
    CHECK((r == Bytes{att::kFindInfoRsp, 1, 7, 0, 0x02, 0x29}));
    // the 128-bit characteristic: a 21-byte entry
    r = m.att({att::kReadByTypeReq, 10, 0, 14, 0, 0x03, 0x28});
    CHECK(r.size() == 2 + 21 && r[1] == 21 && r[4] == 0x2E);
    r = m.att({att::kFindInfoReq, 13, 0, 14, 0});
    CHECK((r == Bytes{att::kFindInfoRsp, 1, 13, 0, 0x02, 0x29, 14, 0, 0x01, 0x29}));
    // malformed requests
    CHECK((m.att({att::kFindInfoReq, 1, 0}) == Bytes{att::kErrorRsp, att::kFindInfoReq, 0, 0, att::kInvalidPdu}));
    CHECK((m.att({att::kReadMultiReq, 1, 0, 2, 0}) == Bytes{att::kErrorRsp, att::kReadMultiReq, 0, 0, att::kRequestNotSupported}));
    CHECK((m.att({0x20, 1, 0}) == Bytes{att::kErrorRsp, 0x20, 0, 0, att::kRequestNotSupported}));
    // reading a declaration is local
    CHECK((m.att({att::kReadReq, 1, 0}) == Bytes{att::kReadRsp, 0x00, 0x18}));
    CHECK((m.att({att::kReadReq, 99, 0}) == Bytes{att::kErrorRsp, att::kReadReq, 99, 0, att::kInvalidHandle}));
    CHECK(t.be.calls.size() == 1);   // no backend call for any of that (only the connect)
}

void test_gatt_read_write_notify() {
    Rig t;
    t.enable_le_events();
    Central m{t, connect(t, 0xC0FFEE)};
    const uint64_t token = t.be.last("connect")->token;
    // read the device name: one WinRT read, answered when it completes
    CHECK(m.send(4, {att::kReadReq, 3, 0}).empty());
    const auto* rd = t.be.last("read");
    CHECK(rd && rd->ref == 1 && rd->token == token);
    // a second request before the answer is ignored (ATT allows one at a time)
    CHECK(m.send(4, {att::kReadReq, 3, 0}).empty());
    CHECK_EQ(std::count_if(t.be.calls.begin(), t.be.calls.end(), [](auto& c) { return c.what == "read"; }), 1);
    Bytes name(40, 'n');   // longer than MTU 23 - 1
    t.c.on_gatt_result(token, rd->req, 0, name, t.now);
    auto r = m.collect(4);
    CHECK(r.size() == 1 && r[0].size() == 23 && r[0][0] == att::kReadRsp);
    // the rest by Read Blob: from the copy, no second WinRT read
    t.be.calls.clear();
    r = m.send(4, {att::kReadBlobReq, 3, 0, 22, 0});
    CHECK(r.size() == 1 && r[0].size() == 1 + 18 && r[0][0] == att::kReadBlobRsp);
    CHECK((m.att({att::kReadBlobReq, 3, 0, 41, 0}) == Bytes{att::kErrorRsp, att::kReadBlobReq, 3, 0, att::kInvalidOffset}));
    CHECK(t.be.calls.empty());
    // read errors from Windows come back as ATT errors (insufficient authentication: pair in Windows)
    m.send(4, {att::kReadReq, 3, 0});
    t.c.on_gatt_result(token, t.be.last("read")->req, att::kInsufficientAuthentication, {}, t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kErrorRsp, att::kReadReq, 3, 0, att::kInsufficientAuthentication}));
    // properties are enforced here: the measurement cannot be read, the name cannot be written
    CHECK((m.att({att::kReadReq, 6, 0}) == Bytes{att::kErrorRsp, att::kReadReq, 6, 0, att::kReadNotPermitted}));
    CHECK((m.att({att::kWriteReq, 3, 0, 'x'}) == Bytes{att::kErrorRsp, att::kWriteReq, 3, 0, att::kWriteNotPermitted}));
    CHECK((m.att({att::kWriteReq, 2, 0, 'x'}) == Bytes{att::kErrorRsp, att::kWriteReq, 2, 0, att::kWriteNotPermitted}));
    // write the control point
    CHECK(m.send(4, {att::kWriteReq, 9, 0, 0x01}).empty());
    const auto* wr = t.be.last("write");
    CHECK(wr && wr->ref == 3 && wr->flag && wr->value == Bytes{0x01});
    t.c.on_gatt_result(token, wr->req, 0, {}, t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && r[0] == Bytes{att::kWriteRsp});
    // write without response on the vendor characteristic: a command, never answered
    CHECK(m.send(4, {att::kWriteCmd, 12, 0, 'h', 'i'}).empty());
    wr = t.be.last("write");
    CHECK(wr && wr->ref == 4 && !wr->flag && wr->req == 0);
    // subscribe to heart rate notifications through the (synthesized) CCCD
    CHECK(m.send(4, {att::kWriteReq, 7, 0, 0x01, 0x00}).empty());
    const auto* sub = t.be.last("subscribe");
    CHECK(sub && sub->ref == 2 && sub->value == Bytes{1});
    t.c.on_gatt_result(token, sub->req, 0, {}, t.now);
    CHECK(m.collect(4).size() == 1);
    CHECK((m.att({att::kReadReq, 7, 0}) == Bytes{att::kReadRsp, 1, 0}));
    t.c.on_value(token, 2, {0x06, 72}, t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kNotify, 6, 0, 0x06, 72}));
    t.c.on_value(token, 4, {1}, t.now);   // not subscribed: nothing
    CHECK(m.collect(4).empty());
    // indications: one at a time, the next after macOS confirms
    m.send(4, {att::kWriteReq, 13, 0, 0x02, 0x00});
    t.c.on_gatt_result(token, t.be.last("subscribe")->req, 0, {}, t.now);
    m.collect(4);
    t.c.on_value(token, 4, {1}, t.now);
    t.c.on_value(token, 4, {2}, t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kIndicate, 12, 0, 1}));
    t.c.from_host(hci::kAclPacket, m.acl_frame(4, {att::kConfirm}), t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kIndicate, 12, 0, 2}));
    // a CCCD write asking for both on an indicate-only characteristic: what it supports
    m.send(4, {att::kWriteReq, 13, 0, 0x03, 0x00});
    CHECK(t.be.last("subscribe")->value == Bytes{2});
    t.c.on_gatt_result(token, t.be.last("subscribe")->req, 0, {}, t.now);
    m.collect(4);
    CHECK((m.att({att::kWriteReq, 13, 0, 1}) == Bytes{att::kErrorRsp, att::kWriteReq, 13, 0, att::kInvalidValueLength}));
}

void test_gatt_long_write_timeout_and_l2cap() {
    Rig t;
    t.enable_le_events();
    Central m{t, connect(t, 0xC0FFEE)};
    const uint64_t token = t.be.last("connect")->token;
    // long write: prepared pieces are echoed, then written in one WinRT write
    CHECK((m.att({att::kPrepWriteReq, 12, 0, 0, 0, 'a', 'b'}) == Bytes{att::kPrepWriteRsp, 12, 0, 0, 0, 'a', 'b'}));
    CHECK((m.att({att::kPrepWriteReq, 12, 0, 2, 0, 'c'}) == Bytes{att::kPrepWriteRsp, 12, 0, 2, 0, 'c'}));
    CHECK(m.send(4, {att::kExecWriteReq, 1}).empty());
    const auto* wr = t.be.last("write");
    CHECK(wr && wr->value == (Bytes{'a', 'b', 'c'}) && wr->flag);
    t.c.on_gatt_result(token, wr->req, 0, {}, t.now);
    auto r = m.collect(4);
    CHECK(r.size() == 1 && r[0] == Bytes{att::kExecWriteRsp});
    // a gap in the offsets is refused; cancel empties the queue
    m.att({att::kPrepWriteReq, 12, 0, 5, 0, 'z'});
    CHECK((m.att({att::kExecWriteReq, 1}) == Bytes{att::kErrorRsp, att::kExecWriteReq, 12, 0, att::kInvalidOffset}));
    m.att({att::kPrepWriteReq, 12, 0, 0, 0, 'z'});
    CHECK((m.att({att::kExecWriteReq, 0}) == Bytes{att::kExecWriteRsp}));
    CHECK((m.att({att::kPrepWriteReq, 3, 0, 0, 0, 'z'}) == Bytes{att::kErrorRsp, att::kPrepWriteReq, 3, 0, att::kWriteNotPermitted}));
    // Windows never answers: Unlikely Error after 25 s, and a late answer is ignored
    m.send(4, {att::kReadReq, 3, 0});
    const uint32_t req = t.be.last("read")->req;
    t.now += 26000;
    t.c.tick(t.now);
    r = m.collect(4);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kErrorRsp, att::kReadReq, 3, 0, att::kUnlikelyError}));
    t.c.on_gatt_result(token, req, 0, {1}, t.now);
    CHECK(m.collect(4).empty());
    // SMP: pairing is refused (Windows pairs, with its own UI)
    r = m.send(6, {0x01, 0x03, 0x00, 0x01, 0x10, 0x07, 0x07});
    CHECK(r.size() == 1 && (r[0] == Bytes{0x05, 0x05}));
    // LE signalling: an L2CAP channel request is refused, an unknown command rejected, a response ignored
    r = m.send(5, {0x14, 9, 10, 0, 0x80, 0, 0x40, 0, 0x17, 0, 0x17, 0, 1, 0});
    CHECK(r.size() == 1 && r[0][0] == 0x15 && r[0][1] == 9 && r[0][12] == 0x02);
    r = m.send(5, {0x0A, 3, 0, 0});
    CHECK(r.size() == 1 && (r[0] == Bytes{0x01, 3, 2, 0, 0, 0}));
    CHECK(m.send(5, {0x13, 4, 2, 0, 0, 0}).empty());
    // an L2CAP frame split over two ACL packets (start, continuation): one NOCP per packet, one answer
    Bytes whole = m.acl_frame(4, {att::kReadReq, 1, 0});
    Bytes l2(whole.begin() + 4, whole.end());
    const uint16_t h = m.handle;
    Bytes a1 = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 4, 0};
    a1.insert(a1.end(), l2.begin(), l2.begin() + 4);
    Bytes a2 = {static_cast<uint8_t>(h), static_cast<uint8_t>((h >> 8) | 0x10), 3, 0};
    a2.insert(a2.end(), l2.begin() + 4, l2.end());
    t.c.from_host(hci::kAclPacket, a1, t.now);
    CHECK(m.collect(4, true).empty());
    t.c.from_host(hci::kAclPacket, a2, t.now);
    r = m.collect(4, true);
    CHECK(r.size() == 1 && (r[0] == Bytes{att::kReadRsp, 0x00, 0x18}));
    // ACL for an unknown handle: dropped, no NOCP
    Bytes stray = {0x99, 0x0E, 3, 0, 1, 2, 3};
    t.c.from_host(hci::kAclPacket, stray, t.now);
    CHECK(t.drain().empty());
    CHECK(t.c.stats().acl_from_host >= 10);
}

void test_l2cap_fragmentation_to_host() {
    ControllerConfig cfg;
    cfg.acl_mtu = 27;
    cfg.att_mtu = 185;
    Rig t(cfg);
    t.enable_le_events();
    Central m{t, connect(t, 0xC0FFEE)};
    const uint64_t token = t.be.last("connect")->token;
    m.att({att::kMtuReq, 185, 0});
    m.send(4, {att::kReadReq, 3, 0});
    t.c.on_gatt_result(token, t.be.last("read")->req, 0, Bytes(100, 7), t.now);
    // 4 + 101 bytes of L2CAP in 27-byte ACL packets: first, then continuations
    auto pk = t.drain();
    CHECK_EQ(pk.size(), size_t{4});
    Bytes l2;
    for (size_t i = 0; i < pk.size(); i++) {
        const uint16_t hdr = static_cast<uint16_t>(pk[i].data[0] | pk[i].data[1] << 8);
        CHECK_EQ(uint16_t(hdr >> 12), uint16_t(i == 0 ? 2 : 1));
        CHECK(pk[i].data.size() - 4 <= 27);
        l2.insert(l2.end(), pk[i].data.begin() + 4, pk[i].data.end());
    }
    CHECK_EQ(l2.size(), size_t{105});
    CHECK_EQ(size_t(l2[0] | l2[1] << 8), size_t{101});
    CHECK_EQ(l2[4], att::kReadRsp);
}

void test_usb_diag() {
    CHECK(usb_diag(0, 0, 0, 0, 0) == "USB: not configured, 0 HCI commands");
    // macOS's HCI Reset refused by a device that only took bRequest 0: the failure this text is for
    CHECK(usb_diag(0, 3, 0x0000E021u, 0x00030000u, 0) ==
          "USB: not configured, 0 HCI commands, 3 refused requests (last: 21 e0 0000 0000 0003)");
    CHECK(usb_diag(42, 0, 0, 0, 1) == "USB: configuration 1, 42 HCI commands");
}

void test_broadcom_vendor() {
    Rig t(controller_config("apple", "wsm-default"));
    CHECK((t.cc(0xFC79) == Bytes{0, 63, 0, 0, 0, 0, 0}));   // verbose config: BCM20702, ROM build 0
    CHECK((t.cc(0xFC5A) == Bytes{0, 0xAC, 0x05, 0x81, 0x82}));   // the dongle's USB ids
    CHECK((t.cc(0xFC6E) == Bytes(9, 0)));
    CHECK_EQ(t.cc(0xFC2E)[0], uint8_t{0});                  // patch RAM download: accepted, ignored
    CHECK_EQ(t.cc(0xFC4C, {0x00, 0x00, 0x08, 0x00, 0xAA})[0], uint8_t{0});
    CHECK_EQ(t.cc(0xFC4E, {0xFF, 0xFF, 0xFF, 0xFF})[0], uint8_t{0});
    CHECK_EQ(t.cc(0xFC01, {1, 2, 3, 4, 5, 6})[0], uint8_t{0});   // Write BD_ADDR: Read BD_ADDR follows
    CHECK((t.cc(hci::kReadBdAddr) == Bytes{0, 1, 2, 3, 4, 5, 6}));
    CHECK_EQ(t.cc(0xFC01, {1, 2})[0], hci::kInvalidParams);
    CHECK((t.cc(0xFCFE, {4}) == Bytes{0, 4, 1, 2}));   // Read FW Info, type 4: normal mode (not UHE)
    CHECK((t.cc(0xFCFE, {1}) == Bytes{0, 1, 0}));
    CHECK_EQ(t.cc(0xFCFE)[0], hci::kInvalidParams);
    CHECK_EQ(t.cc(0xFCFF)[0], hci::kUnknownCommand);         // not one of them
    CHECK((t.c.stats().unknown_opcodes == std::vector<uint16_t>{0xFCFF}));
    CHECK_EQ(t.c.stats().vendor_opcodes.size(), size_t{8});
    CHECK_EQ(t.c.stats().recent_opcodes.size(), ControllerStats::kRecent);   // the last 12, oldest first
    CHECK_EQ(t.c.stats().recent_opcodes.back(), uint16_t{0xFCFF});
    // an Intel identity is no Broadcom chip
    Rig i(controller_config("intel", "wsm-default"));
    CHECK_EQ(i.cc(0xFC79)[0], hci::kUnknownCommand);
    CHECK(i.c.stats().vendor_opcodes.empty());
}

// macOS 26's bluetoothd init for a Broadcom chip, in the order of its step table (disassembly of 26.7.3): every step
// must answer status 0, or the stack init fails and launchd relaunches bluetoothd ("Address NULL, State Off").
void test_macos_init() {
    for (const char* id : {"bcm20702", "apple"}) {
        Rig t(controller_config(id, "wsm-default"));
        const std::vector<std::pair<uint16_t, Bytes>> steps = {
            {0x0C03, {}},                                    // Reset
            {0xFC79, {}},                                    // Read Verbose Config Version Info
            {0xFCFE, {4}},                                   // Read FW Info (UHE mode)
            {0x0C0D, {0, 0, 0, 0, 0, 0, 1}},                 // Read Stored Link Key (all)
            {0x1001, {}}, {0x1002, {}}, {0x1009, {}},        // Local Version, Supported Commands, BD_ADDR
            {0x1003, {}}, {0x1004, {1}}, {0x2003, {}},       // features, extended features, LE features
            {0x0C01, Bytes(8, 0xFF)}, {0x0C63, Bytes(8, 0)}, {0x2001, Bytes(8, 0xFF)},   // event masks
            {0x0C56, {1}}, {0x0C6D, {1, 0}},                 // Simple Pairing, LE Host Supported
            {0x2002, {}}, {0x202F, {}}, {0x201C, {}}, {0x200F, {}}, {0x1005, {}},
            {0x0C33, {0xFD, 0x03, 0x40, 0x08, 0x00, 0x08, 0x00}},   // Host Buffer Size
            {0x0C5B, {0}},                                   // Write Default Erroneous Data Reporting
        };
        for (const auto& [op, params] : steps) {
            const Bytes r = t.cc(op, params);
            if (r.empty() || r[0] != 0) std::printf("  %s: step %04x answered %02x\n", id, op, r.empty() ? 0xFF : r[0]);
            CHECK(!r.empty() && r[0] == 0);
        }
        CHECK((t.cc(0xFCFE, {4}) == Bytes{0, 4, 1, 2}));
        CHECK_EQ(t.c.stats().unknown_commands, uint64_t{0});
    }
}

void test_config() {
    auto a = bd_addr_for("wsm-default"), b = bd_addr_for("wsm-default"), c = bd_addr_for("other-vm");
    CHECK(a == b);                       // stable across starts: macOS keeps its Bluetooth address
    CHECK(a != c);
    CHECK_EQ(a[5] & 0xC0, 0);
    CHECK(!(a[5] == 0 && a[4] == 0));
    ControllerConfig bcm = controller_config("bcm20702", "wsm-default"), gen = controller_config("generic", "wsm-default");
    CHECK_EQ(bcm.manufacturer, uint16_t{15});
    CHECK_EQ(gen.manufacturer, uint16_t{0xFFFF});
    CHECK_EQ(controller_config("apple", "wsm-default").manufacturer, uint16_t{15});   // Apple's modules: Broadcom chips
    CHECK_EQ(controller_config("intel", "wsm-default").manufacturer, uint16_t{2});
    CHECK(bcm.bd_addr == a);
    Rig t(gen);
    Bytes addr = t.cc(hci::kReadBdAddr);
    CHECK(Bytes(addr.begin() + 1, addr.end()) == Bytes(a.begin(), a.end()));
}

} // namespace

int main() {
    test_config();
    test_le_scan();
    test_adv_masks_and_truncation();
    test_usb_diag();
    test_broadcom_vendor();
    test_macos_init();
    test_att_layout();
    test_connect_direct();
    test_connect_accept_list_and_cancel();
    test_gatt_discovery();
    test_gatt_read_write_notify();
    test_gatt_long_write_timeout_and_l2cap();
    test_l2cap_fragmentation_to_host();
    test_init_sequence();
    test_unknown_and_malformed();
    test_names_and_settings();
    test_classic_stub();
    test_event_masks();
    test_le_encrypt_and_rand();
    test_uuid();
    return finish("wsm_bt_tests");
}
