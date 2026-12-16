#pragma once
// link_lifetime.hpp - how long wsmd keeps the links it makes for QEMU's virtual devices (wsm-bt's Bluetooth link, wsm-uvc's
// camera mailbox). Pure; DeviceHost feeds it the 2-second "is macOS running" observations (docs/virtual-devices.md).
//
// qemu_args() makes the links before reims-ctl starts QEMU, and QEMU opens them while it starts, seconds later. Closing
// them on the first "not running" observation removed them before QEMU got there: wsm-bt failed with "no Bluetooth link"
// and the Mac did not start. So links made for a start live:
//   - until QEMU has run and then been stopped for kStopGraceMs (a quick stop-and-start, such as reims-ctl's second
//     attempt, keeps them), or
//   - if QEMU never ran, for kStartGraceMs after they were made (the start failed or was cancelled).
// qemu_args() replaces them at the next start anyway.
#include <cstdint>

namespace wsm::devices {

class LinkLifetime {
public:
    static constexpr uint64_t kStartGraceMs = 180000;   // a slow cold start, reims-ctl's second attempt included
    static constexpr uint64_t kStopGraceMs = 15000;

    // Links were made (qemu_args(), or adopted while QEMU runs).
    void armed(uint64_t now_ms) {
        armed_ = true;
        at_ = now_ms;
        seen_running_ = false;
        stopped_ = false;
    }
    // One observation. true: close the links now (the lifetime is then disarmed until the next armed()).
    bool tick(bool running, uint64_t now_ms) {
        if (!armed_) return false;
        if (running) {
            seen_running_ = true;
            stopped_ = false;
            return false;
        }
        if (!seen_running_) return now_ms - at_ >= kStartGraceMs ? disarm() : false;
        if (!stopped_) {
            stopped_ = true;
            stopped_at_ = now_ms;
        }
        return now_ms - stopped_at_ >= kStopGraceMs ? disarm() : false;
    }
    bool is_armed() const { return armed_; }
    bool seen_running() const { return seen_running_; }

private:
    bool disarm() {
        armed_ = false;
        return true;
    }
    bool armed_ = false, seen_running_ = false, stopped_ = false;
    uint64_t at_ = 0, stopped_at_ = 0;
};

} // namespace wsm::devices
