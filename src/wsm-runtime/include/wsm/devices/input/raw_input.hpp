#pragma once
// raw_input.hpp - Windows side of WSM's virtual input devices (docs/virtual-devices.md, "Input"). Windows only;
// implementation in src/devices/raw_input.cpp. Translation and policy are the pure parts in hid.hpp / policy.hpp.
//
// Keyboards and mice are read with Raw Input (RIDEV_INPUTSINK: also while another window has focus, so "always"
// works; Windows still receives every event - nothing is hidden from it). XInput pads are polled (250 Hz while
// connected, empty slots once a second: XInputGetState on an empty slot is slow). Each shared device becomes one HID
// channel through the sink; reports go out only while the policy allows (focused / always).
#ifdef _WIN32
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "../../bus/wsm_bus_proto.h"
#include "hid.hpp"
#include "policy.hpp"

namespace wsm::devices::input {

// Where devices and reports go: wsmd implements it on HostBus (announce a WSMBUS_CLASS_HID channel, write HID_INPUT
// frames). Called from InputHost's threads, never concurrently (InputHost serializes the calls).
class HidSink {
public:
    virtual ~HidSink() = default;
    // Announce a device; returns a handle (the bus channel) or < 0.
    virtual int add(const InputDevice& dev, std::span<const uint8_t> announce_descriptor) = 0;
    virtual void remove(int handle) = 0;
    virtual void report(int handle, std::span<const uint8_t> report, uint64_t when_ns) = 0;
};

class InputHost {
public:
    InputHost(HidSink& sink, std::vector<InputRule> rules);
    ~InputHost();
    InputHost(const InputHost&) = delete;
    InputHost& operator=(const InputHost&) = delete;

    // Starts the Raw Input window thread and the XInput thread. 0, or WSMBUS_E_IO.
    int32_t start();
    void stop();
    // From the display window: does the VM window have keyboard focus? Leaving focus releases every key/button the
    // Mac sees as held (no stuck keys) for devices shared only while focused.
    void set_vm_focused(bool focused);
    // New rules (Manager change): devices that become "off" are removed from the Mac, newly enabled ones announced.
    void set_rules(std::vector<InputRule> rules);
    // An output report from the Mac (WSMBUS_HID_OUTPUT on the device's channel): rumble for pads; keyboard LEDs are
    // ignored (the Windows keyboard's lock state belongs to Windows).
    void output(int handle, std::span<const uint8_t> report);

    struct Listed {
        InputDevice dev;
        Forward forward;
        int handle;   // < 0 when not shared
    };
    std::vector<Listed> devices() const;   // for the Manager's Devices page

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::devices::input
#endif
