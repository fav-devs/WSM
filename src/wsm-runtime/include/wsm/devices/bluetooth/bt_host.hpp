#pragma once
// bt_host.hpp - wsmd's side of the Mac's virtual Bluetooth controller (docs/virtual-devices.md, "Bluetooth"). Windows
// only; implementation in src/devices/bt_host.cpp (the link thread) and src/devices/bt_winrt.cpp (Windows' radio).
//
//   before macOS starts   create(): the link section and its two events, which QEMU's wsm-bt dongle opens.
//   while QEMU runs       start(): one thread moves HCI packets between the link and the controller emulator
//                         (hci_controller.hpp), and runs what the WinRT backend reports on that same thread.
//   macOS stops           stop() / destruction: the thread ends, Windows' scans and connections are closed.
//
// Windows keeps its Bluetooth radio: the backend uses WinRT (Windows.Devices.Bluetooth) like any app, so Windows' own
// devices stay connected and Windows' pairing UI does any pairing. Nothing here is needed for macOS to run.
#ifdef _WIN32
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "ble_backend.hpp"
#include "hci_controller.hpp"

namespace wsm::devices::bt {

class BtHost {
public:
    // vm_name: wsm-bt's name= (section Local\WSM.Bt.<vm>.shm); identity: wsm-bt's identity= (bcm20702 / generic).
    BtHost(std::string vm_name, std::string identity);
    ~BtHost();
    BtHost(const BtHost&) = delete;
    BtHost& operator=(const BtHost&) = delete;

    // Creates (or, after a wsmd restart while QEMU runs, reopens) the link. 0, WSMBUS_E_INVAL (bad name) or
    // WSMBUS_E_IO; error() then says why (for runtime.log), reopened() whether QEMU's existing link was kept.
    int32_t create();
    const std::string& error() const;
    bool reopened() const;
    void start();
    void stop();
    bool qemu_alive() const;   // dev_alive moved in the last ~3 s
    // One line for DeviceHost::status(): "bluetooth: QEMU reading, 41 commands (2 unknown: fc79 fc6d), scanning, ...".
    std::string status_line() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Work for the controller's thread: the backend's results.
using ControllerTask = std::function<void(Controller&)>;

// Windows' radio for the controller (bt_winrt.cpp). `post` hands a task to the controller's thread and wakes it; it is
// safe from any thread. `note` records a line for the status ("Windows Bluetooth is off", ...).
std::unique_ptr<BleBackend> make_winrt_backend(std::function<void(ControllerTask)> post, std::function<void(std::string)> note);

} // namespace wsm::devices::bt
#endif
