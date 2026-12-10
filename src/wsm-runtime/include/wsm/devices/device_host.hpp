#pragma once
// device_host.hpp - wsmd's owner of the virtual devices (docs/virtual-devices.md). Windows only; implementation in
// src/devices/device_host.cpp.
//
//   before macOS starts   qemu_args(): which QEMU devices to add (only those this QEMU has); creates the UVC camera's
//                         mailbox first when the camera route is "uvc".
//   while macOS runs      vm_running(true): one bus thread opens QEMU's WSM bus section, announces the devices from
//                         the settings (speakers, microphone, camera, keyboards/mice/pads, Wi-Fi status) and runs a
//                         runner per channel the Mac opens (WASAPI, Media Foundation, HID reports).
//   macOS stops           vm_running(false): everything is closed; nothing of it stays open on Windows.
//
// Every runner touches Windows hardware only while the Mac uses it (an open channel), and Windows' privacy switches
// are checked first (microphone, camera). Nothing here is needed for macOS to run: any failure leaves the devices off.
#ifdef _WIN32
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "device_settings.hpp"
#include "wsm/bus/meminfo.hpp"

namespace wsm::devices {

class DeviceHost {
public:
    // root: the WSM folder (to find QEMU); vm_name: the name= of the QEMU devices (sections Local\WSM.Bus.<vm>.*).
    DeviceHost(std::string root, std::string vm_name);
    ~DeviceHost();
    DeviceHost(const DeviceHost&) = delete;
    DeviceHost& operator=(const DeviceHost&) = delete;

    // New settings. Input rules apply at once; the rest at the next vm_running(true) / qemu_args().
    void set_settings(const DeviceSettings& s);
    // QEMU arguments for the next start of macOS (may create the camera mailbox). `skipped` lists what was left out.
    std::string qemu_args(std::vector<std::string>* skipped = nullptr);
    void vm_running(bool running);
    // From the display code: a WSM window (the Mac's) has keyboard focus.
    void set_vm_focused(bool focused);

    struct Status {
        bool bus_open = false, session = false;
        std::vector<std::string> devices;   // "speakers: open", "camera (uvc): 1204 images", ...
        std::string last_error;
    };
    Status status() const;

    // Adaptive memory (docs/adaptive-memory.md): while the bus is open, once a second the PC's side is written to the bus
    // header (free memory, the limit, off) and the Mac's report is read back. memory_json() = bus::mem::state_json(...),
    // plus "bus_open". Safe from any thread.
    // The settings' "release" (balloon= of wsm-bus-pci) applies at the next qemu_args(), i.e. the next start of macOS.
    void set_memory_settings(const bus::mem::Settings& s);
    std::string memory_json() const;
    // balloon= the last qemu_args() gave wsm-bus-pci, with "auto" resolved ("" = no wsm-bus-pci): the release guard's input.
    std::string started_release() const;
    // QEMU's process id (0 = not running), for the host-side check that released memory left QEMU's working set
    // ("verify" in memory_json()). Called from the bus thread once a second.
    void set_qemu_pid_provider(std::function<uint32_t()> f);
    // The wsm-bus-pci name= in the running VM's arguments ("" = no such device; the VM id is tried then). Called before
    // each try to open the bus, and every 2 s while macOS runs without the bus thread (a device in vm.toml starts it).
    // memory_json()'s "bus" says why the bus is not open (bus_connect.hpp).
    void set_bus_name_provider(std::function<std::string()> f);

    // The Windows devices the settings can name, for the Manager's Devices page (GET /api/devices/endpoints):
    // {"ok":true,"outputs":[{"name","default"}],"inputs":[...],"cameras":[{"name"}],"mic_denied":b,"camera_denied":b}.
    // Talks to WASAPI and Media Foundation (a camera list can take a second); safe from any thread.
    static std::string endpoints_json();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::devices
#endif
