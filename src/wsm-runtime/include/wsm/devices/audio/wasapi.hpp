#pragma once
// Windows side of the WSM Audio devices (docs/virtual-devices.md, "Audio"): WASAPI endpoints behind the pure bridges of
// bridge.hpp, and one thread per open bus channel. Windows only; implementation in src/devices/wasapi_audio.cpp.
//
// Output ("WSM Speakers" on the Mac): shared-mode, event-driven render on the chosen Windows endpoint (default: the
//   default console device), float32 at the endpoint mix format. Our audio session is named "Mac (WSM)" in the Volume Mixer;
//   its volume/mute is kept in sync with the Mac's output volume (both directions, AU_VOLUME).
// Input ("WSM Microphone" on the Mac): shared-mode, event-driven capture of the chosen Windows microphone. Opened only while
//   the Mac records (the channel is open), so the Windows microphone indicator is lit exactly when a Mac app listens.
//   Windows consent ("Let desktop apps access your microphone") is checked first: denied -> OPEN refused with E_PERM and
//   the Manager says why; capture failing later with E_ACCESSDENIED closes the channel the same way.
#ifdef _WIN32
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../../bus/ring.hpp"
#include "../../bus/wsm_bus_devices.h"
#include "bridge.hpp"

namespace wsm::devices::audio {

struct EndpointInfo {
    std::wstring id;          // IMMDevice id: stable across reboots, what the config stores
    std::string name;         // friendly name, UTF-8
    bool is_default = false;
    Format mix;               // shared-mode mix format
};

// Active endpoints (capture = microphones). Empty on failure.
std::vector<EndpointInfo> list_endpoints(bool capture);
// "Let desktop apps access your microphone" (global switch + per-program entry for this exe), see audio_input.hpp.
bool microphone_consent_denied();

// One channel's worth of audio: owns the WASAPI client and the thread that moves samples between it and the bus rings.
class AudioChannelRunner {
public:
    enum class Direction { MacToWindows, WindowsToMac };
    // notify: HostBus::notify for this channel (wakes the Mac when we wrote to its ring); lock free.
    AudioChannelRunner(Direction dir, std::wstring endpoint_id, const wsmbus_audio_open& params, bus::Ring* to_mac,
                       bus::Ring* from_mac, std::function<void()> notify);
    ~AudioChannelRunner();
    AudioChannelRunner(const AudioChannelRunner&) = delete;
    AudioChannelRunner& operator=(const AudioChannelRunner&) = delete;

    // Opens the endpoint and starts the thread. Returns 0 or WSMBUS_E_PERM (consent) / WSMBUS_E_NOENT (device gone) /
    // WSMBUS_E_IO. Called from the bus thread while answering OPEN.
    int32_t start();
    void stop();
    BridgeStats stats() const;
    // Called when the endpoint failed after start (unplugged, consent withdrawn): the owner closes the channel.
    std::function<void(int32_t reason)> on_failed;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wsm::devices::audio
#endif
