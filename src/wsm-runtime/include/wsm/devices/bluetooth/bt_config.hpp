#pragma once
// bt_config.hpp - the emulated controller's identity for a VM (docs/virtual-devices.md, "Bluetooth"): what Read Local
// Version reports must match the USB identity QEMU's wsm-bt dongle shows (identity=), and the controller's address is
// stable per VM, so macOS keeps the same Bluetooth address across restarts. Pure C++20 (tests/bus/wsm_bt_tests.cpp).
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

#include "hci_controller.hpp"

namespace wsm::devices::bt {

// A stable address for the VM's controller (wire order). Never all-zero or all-one; the two top bits of the most
// significant byte are cleared, so it never reads as a random static address if a stack looks at it that way.
inline std::array<uint8_t, 6> bd_addr_for(const std::string& vm_name) {
    uint64_t h = 0xcbf29ce484222325ull;   // FNV-1a
    for (char c : "WSM.Bt." + vm_name) {
        h ^= static_cast<uint8_t>(c);
        h *= 0x100000001b3ull;
    }
    std::array<uint8_t, 6> a{};
    for (size_t i = 0; i < 6; i++) a[i] = static_cast<uint8_t>(h >> (8 * i));
    a[5] &= 0x3F;
    if (a[5] == 0 && a[4] == 0) a[4] = 0x57;   // avoid 00:00:..., which some stacks treat as "no address"
    return a;
}

// identity = "bcm20702" (default), "apple", "intel" or "generic", as wsm-bt's identity= property. Broadcom and Apple
// report a BCM20702 (Apple's modules of that era are Broadcom chips); Intel reports Intel (2), so the host takes its
// Intel path; generic reports "not assigned".
inline ControllerConfig controller_config(const std::string& identity, const std::string& vm_name) {
    ControllerConfig c;
    c.bd_addr = bd_addr_for(vm_name);
    if (identity == "apple") {
        c.usb_vid = 0x05AC;
        c.usb_pid = 0x8281;
    } else if (identity == "intel") {
        c.usb_vid = 0x8087;
        c.usb_pid = 0x0029;
        c.manufacturer = 2;
        c.hci_revision = 0x0100;
        c.lmp_subversion = 0x0100;
    } else if (identity == "generic") {
        c.usb_vid = 0x1234;
        c.usb_pid = 0x5742;
        c.manufacturer = 0xFFFF;   // "not assigned": no vendor-specific setup is tried by the host
        c.lmp_subversion = 0x0001;
        c.hci_revision = 0x0001;
    }
    return c;
}

// What macOS's USB side did with the dongle, from the link header's diagnosis fields (QEMU fills them): whether it
// configured the device, how many HCI commands came over the control endpoint, and the last control request the device
// refused, as its setup packet (bmRequestType bRequest wValue wIndex wLength, hex).
inline std::string usb_diag(uint32_t usb_cmds, uint32_t usb_stalls, uint32_t stall_lo, uint32_t stall_hi, uint32_t config) {
    std::string s = config ? "USB: configuration " + std::to_string(config) : std::string("USB: not configured");
    s += ", " + std::to_string(usb_cmds) + " HCI commands";
    if (usb_stalls) {
        char b[96];
        std::snprintf(b, sizeof(b), ", %u refused requests (last: %02x %02x %04x %04x %04x)", usb_stalls, stall_lo & 0xFF,
                      (stall_lo >> 8) & 0xFF, stall_lo >> 16, stall_hi & 0xFFFF, stall_hi >> 16);
        s += b;
    }
    return s;
}

} // namespace wsm::devices::bt
