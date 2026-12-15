// wsm_bt_tests.cpp - wsmd's Bluetooth controller emulator (src/wsm-runtime/include/wsm/devices/bluetooth/): the HCI
// commands macOS sends to bring a controller up, the Classic stub, LE scanning, LE connections, L2CAP and the GATT proxy
// (ATT server). A fake backend stands in for Windows' WinRT. Runs on Linux (tests/bus/run.sh) and in the Windows CTest.
#include <cstring>
#include <string>
#include <vector>

#include "test_util.hpp"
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
    std::vector<Call> calls;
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
    // a Broadcom vendor command (Read Verbose Config Version Info): Unknown HCI Command, remembered for diagnostics
    CHECK_EQ(t.cc(hci::op(0x3F, 0x79))[0], hci::kUnknownCommand);
    CHECK_EQ(t.cc(hci::op(0x3F, 0x79))[0], hci::kUnknownCommand);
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

void test_config() {
    auto a = bd_addr_for("wsm-default"), b = bd_addr_for("wsm-default"), c = bd_addr_for("other-vm");
    CHECK(a == b);                       // stable across starts: macOS keeps its Bluetooth address
    CHECK(a != c);
    CHECK_EQ(a[5] & 0xC0, 0);
    CHECK(!(a[5] == 0 && a[4] == 0));
    ControllerConfig bcm = controller_config("bcm20702", "wsm-default"), gen = controller_config("generic", "wsm-default");
    CHECK_EQ(bcm.manufacturer, uint16_t{15});
    CHECK_EQ(gen.manufacturer, uint16_t{0xFFFF});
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
    test_init_sequence();
    test_unknown_and_malformed();
    test_names_and_settings();
    test_classic_stub();
    test_event_masks();
    test_le_encrypt_and_rand();
    test_uuid();
    return finish("wsm_bt_tests");
}
