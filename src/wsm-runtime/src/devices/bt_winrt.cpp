// bt_winrt.cpp - Windows' Bluetooth radio for the Mac's emulated controller (bt_host.hpp, make_winrt_backend), through
// WinRT's Windows.Devices.Bluetooth like any desktop app: Windows keeps the radio, its own devices stay connected.
//
// Every WinRT call runs on the backend's own MTA worker thread (calls from the controller are queued to it and never
// block); WinRT's event handlers run on its thread pool. Results go back to the controller's thread through `post`.
//
// Stage 2: advertisements (BluetoothLEAdvertisementWatcher). Connections and GATT: stage 3.
//
// Not compiled on Linux: the C++/WinRT projection headers come with the Windows SDK (MSVC builds this file).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "wsm/devices/bluetooth/bt_host.hpp"

namespace wsm::devices::bt {
namespace {

namespace wb = winrt::Windows::Devices::Bluetooth;
namespace wba = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace ws = winrt::Windows::Storage::Streams;

std::vector<uint8_t> to_bytes(const ws::IBuffer& b) {
    std::vector<uint8_t> v;
    if (!b) return v;
    v.resize(b.Length());
    if (!v.empty()) ws::DataReader::FromBuffer(b).ReadBytes(winrt::array_view<uint8_t>(v));
    return v;
}

// One thread with a job queue: where all WinRT calls of the backend run.
class Worker {
public:
    Worker() : th_([this] { loop(); }) {}
    ~Worker() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            quit_ = true;
        }
        cv_.notify_all();
        th_.join();
    }
    void run(std::function<void()> f) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            jobs_.push_back(std::move(f));
        }
        cv_.notify_all();
    }

private:
    void loop() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        for (;;) {
            std::function<void()> f;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return quit_ || !jobs_.empty(); });
                if (jobs_.empty()) break;   // quit, and nothing left
                f = std::move(jobs_.front());
                jobs_.pop_front();
            }
            try {
                f();
            } catch (...) {
                // a WinRT error in one job never ends the worker; the job reports its own failure where it matters
            }
        }
        winrt::uninit_apartment();
    }
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> jobs_;
    bool quit_ = false;
    std::thread th_;   // last: started after the members it uses
};

class WinRtBackend final : public BleBackend {
public:
    WinRtBackend(std::function<void(ControllerTask)> post, std::function<void(std::string)> note)
        : post_(std::move(post)), note_(std::move(note)) {}
    ~WinRtBackend() override {
        worker_.run([this] { stop_watcher(); });
        // ~Worker runs the queued jobs, then ends (members below it are destroyed after it)
    }

    void scan(bool on, bool active) override {
        worker_.run([this, on, active] {
            if (!on) {
                stop_watcher();
                return;
            }
            if (!watcher_) make_watcher();
            const auto mode = active ? wba::BluetoothLEScanningMode::Active : wba::BluetoothLEScanningMode::Passive;
            if (watcher_.Status() == wba::BluetoothLEAdvertisementWatcherStatus::Started) {
                if (watcher_.ScanningMode() == mode) return;
                watcher_.Stop();   // the mode can only change while stopped
            }
            watcher_.ScanningMode(mode);
            watcher_.Start();
        });
    }

    // stage 3 (the controller does not open connections yet)
    void connect(uint64_t, const Address&) override {}
    void disconnect(uint64_t) override {}
    void read(uint64_t, uint32_t, uint32_t) override {}
    void write(uint64_t, uint32_t, uint32_t, std::vector<uint8_t>, bool) override {}
    void subscribe(uint64_t, uint32_t, uint32_t, uint16_t) override {}

private:
    void make_watcher() {
        watcher_ = wba::BluetoothLEAdvertisementWatcher();
        received_ = watcher_.Received([post = post_](const wba::BluetoothLEAdvertisementWatcher&,
                                                     const wba::BluetoothLEAdvertisementReceivedEventArgs& e) {
            Advertisement a;
            a.addr.value = e.BluetoothAddress() & 0xFFFFFFFFFFFFull;
            a.addr.type = e.BluetoothAddressType() == wb::BluetoothAddressType::Random ? 1 : 0;
            const auto t = static_cast<int>(e.AdvertisementType());   // same numbering as HCI for 0..4
            a.adv_type = static_cast<uint8_t>(t >= 0 && t <= 4 ? t : 3);   // newer (extended) types: non-connectable
            a.rssi = static_cast<int8_t>(std::clamp<int>(e.RawSignalStrengthInDBm(), -127, 20));
            for (const auto& sec : e.Advertisement().DataSections()) {
                const auto d = to_bytes(sec.Data());
                if (d.size() > 254) continue;
                a.data.push_back(static_cast<uint8_t>(d.size() + 1));
                a.data.push_back(sec.DataType());
                a.data.insert(a.data.end(), d.begin(), d.end());
            }
            post([a = std::move(a)](Controller& c) { c.on_advertisement(a, GetTickCount64()); });
        });
        stopped_ = watcher_.Stopped([note = note_](const wba::BluetoothLEAdvertisementWatcher&,
                                                   const wba::BluetoothLEAdvertisementWatcherStoppedEventArgs& e) {
            switch (e.Error()) {
            case wb::BluetoothError::Success: break;
            case wb::BluetoothError::RadioNotAvailable: note("no Bluetooth radio, or it is off"); break;
            case wb::BluetoothError::DisabledByPolicy: note("Bluetooth is disabled by policy"); break;
            case wb::BluetoothError::DisabledByUser: note("Bluetooth is turned off in Windows"); break;
            case wb::BluetoothError::ConsentRequired: note("Windows asks for consent to use Bluetooth"); break;
            default: note("Windows stopped the Bluetooth scan (error " + std::to_string(static_cast<int>(e.Error())) + ")"); break;
            }
        });
    }
    void stop_watcher() {
        if (!watcher_) return;
        try {
            watcher_.Stop();
        } catch (...) {
        }
        watcher_.Received(received_);
        watcher_.Stopped(stopped_);
        watcher_ = nullptr;
    }

    std::function<void(ControllerTask)> post_;
    std::function<void(std::string)> note_;
    wba::BluetoothLEAdvertisementWatcher watcher_{nullptr};   // worker thread only
    winrt::event_token received_{}, stopped_{};
    Worker worker_;   // last: destroyed first, after its queue is drained
};

} // namespace

std::unique_ptr<BleBackend> make_winrt_backend(std::function<void(ControllerTask)> post, std::function<void(std::string)> note) {
    return std::make_unique<WinRtBackend>(std::move(post), std::move(note));
}

} // namespace wsm::devices::bt
