// bt_winrt.cpp - Windows' Bluetooth radio for the Mac's emulated controller (bt_host.hpp, make_winrt_backend).
// Stage 1: no radio work yet. The controller comes up empty (no scan results, connections are never established),
// which is what keeps macOS's bluetoothd running.
#include "wsm/devices/bluetooth/bt_host.hpp"

namespace wsm::devices::bt {
namespace {

class NoRadio final : public BleBackend {
public:
    explicit NoRadio(std::function<void(std::string)> note) { note("LE bridge not built in (stage 1)"); }
    void scan(bool, bool) override {}
    void connect(uint64_t, const Address&) override {}
    void disconnect(uint64_t) override {}
    void read(uint64_t, uint32_t, uint32_t) override {}
    void write(uint64_t, uint32_t, uint32_t, std::vector<uint8_t>, bool) override {}
    void subscribe(uint64_t, uint32_t, uint32_t, uint16_t) override {}
};

} // namespace

std::unique_ptr<BleBackend> make_winrt_backend(std::function<void(ControllerTask)>, std::function<void(std::string)> note) {
    return std::make_unique<NoRadio>(std::move(note));
}

} // namespace wsm::devices::bt
