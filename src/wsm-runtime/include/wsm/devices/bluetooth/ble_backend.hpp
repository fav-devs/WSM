#pragma once
// ble_backend.hpp - what wsmd's Bluetooth controller emulator (hci_controller.hpp) needs from Windows: LE scanning,
// connecting, and GATT on a connected device. Windows implements it with WinRT (src/devices/bt_winrt.cpp); the tests
// with a fake. Pure C++20.
//
// Threading: the controller calls the backend from its own thread, and every result comes back to the controller on
// that same thread (wsmd's Bluetooth thread drains a queue the backend fills; see bt_host.cpp). A backend call never
// blocks.
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::devices::bt {

// A 128-bit UUID in Bluetooth wire order (little endian: the last byte of the textual form comes first).
struct Uuid {
    std::array<uint8_t, 16> le{};

    // xxxxxxxx-0000-1000-8000-00805F9B34FB, wire order
    static constexpr std::array<uint8_t, 16> kBase = {0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80,
                                                      0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    static Uuid from16(uint16_t v) {
        Uuid u;
        u.le = kBase;
        u.le[12] = static_cast<uint8_t>(v);
        u.le[13] = static_cast<uint8_t>(v >> 8);
        return u;
    }
    // From 2 or 16 wire bytes (ATT); false for any other length.
    static bool from_wire(const uint8_t* p, size_t n, Uuid& out) {
        if (n == 2) {
            out = from16(static_cast<uint16_t>(p[0] | p[1] << 8));
            return true;
        }
        if (n != 16) return false;
        for (size_t i = 0; i < 16; i++) out.le[i] = p[i];
        return true;
    }
    // From the fields of a Windows GUID (Data1..Data4), e.g. winrt::guid.
    static Uuid from_guid(uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t d4[8]) {
        uint8_t be[16] = {static_cast<uint8_t>(d1 >> 24), static_cast<uint8_t>(d1 >> 16), static_cast<uint8_t>(d1 >> 8),
                          static_cast<uint8_t>(d1),       static_cast<uint8_t>(d2 >> 8),  static_cast<uint8_t>(d2),
                          static_cast<uint8_t>(d3 >> 8),  static_cast<uint8_t>(d3)};
        for (int i = 0; i < 8; i++) be[8 + i] = d4[i];
        Uuid u;
        for (size_t i = 0; i < 16; i++) u.le[i] = be[15 - i];
        return u;
    }
    bool is16() const {
        for (size_t i = 0; i < 16; i++)
            if (i != 12 && i != 13 && le[i] != kBase[i]) return false;
        return true;
    }
    uint16_t short16() const { return static_cast<uint16_t>(le[12] | le[13] << 8); }
    bool is(uint16_t v) const { return is16() && short16() == v; }
    // Wire form for ATT: 2 bytes when it is a 16-bit UUID, else 16.
    std::vector<uint8_t> wire() const {
        if (is16()) return {le[12], le[13]};
        return {le.begin(), le.end()};
    }
    std::string str() const {
        static const char* hex = "0123456789abcdef";
        std::string s;
        for (int i = 15; i >= 0; i--) {
            s += hex[le[static_cast<size_t>(i)] >> 4];
            s += hex[le[static_cast<size_t>(i)] & 15];
            if (i == 12 || i == 10 || i == 8 || i == 6) s += '-';
        }
        return s;
    }
    bool operator==(const Uuid&) const = default;
};

struct Address {
    uint64_t value = 0;   // 48 bits; byte 0 of the wire form is the least significant
    uint8_t type = 0;     // 0 public, 1 random (HCI / WinRT BluetoothAddressType numbering)
    bool operator==(const Address&) const = default;
    bool operator<(const Address& o) const { return value != o.value ? value < o.value : type < o.type; }
};

// One received advertisement or scan response, as the radio got it.
struct Advertisement {
    Address addr;
    uint8_t adv_type = 0;        // HCI numbering: 0 ADV_IND, 1 ADV_DIRECT_IND, 2 ADV_SCAN_IND, 3 ADV_NONCONN_IND, 4 SCAN_RSP
    int8_t rssi = 127;           // dBm, 127 = unknown
    std::vector<uint8_t> data;   // AD structures (len, type, data)...
};

// The remote device's GATT database as Windows discovered it. `ref` is the backend's own name for a characteristic or
// descriptor; the controller hands it back in read/write/subscribe and never interprets it.
struct GattDescriptorInfo {
    Uuid uuid;
    uint32_t ref = 0;
};
struct GattCharacteristicInfo {
    Uuid uuid;
    uint8_t props = 0;           // characteristic properties (Core Vol 3 Part G 3.3.1.1): 0x02 read, 0x04 write without
                                 // response, 0x08 write, 0x10 notify, 0x20 indicate, ...
    uint32_t ref = 0;
    std::vector<GattDescriptorInfo> descriptors;   // a CCCD (0x2902) here or not: the controller adds one if missing
};
struct GattServiceInfo {
    Uuid uuid;
    bool primary = true;
    std::vector<GattCharacteristicInfo> characteristics;
};
using GattTree = std::vector<GattServiceInfo>;

class BleBackend {
public:
    virtual ~BleBackend() = default;
    // Watch advertisements (results: Controller::on_advertisement) or stop.
    virtual void scan(bool on, bool active) = 0;
    // Open a connection and read the GATT database. Result: Controller::on_connected(token, ...), exactly once.
    virtual void connect(uint64_t token, const Address& a) = 0;
    // Close a connection (also one still being opened). No result.
    virtual void disconnect(uint64_t token) = 0;
    // GATT operations on a connection. Result: Controller::on_gatt_result(token, req, ...), exactly once each.
    virtual void read(uint64_t token, uint32_t req, uint32_t ref) = 0;
    virtual void write(uint64_t token, uint32_t req, uint32_t ref, std::vector<uint8_t> value, bool with_response) = 0;
    // CCCD of a characteristic: 0 off, 1 notifications, 2 indications. Values arrive through Controller::on_value.
    virtual void subscribe(uint64_t token, uint32_t req, uint32_t char_ref, uint16_t cccd) = 0;
};

} // namespace wsm::devices::bt
