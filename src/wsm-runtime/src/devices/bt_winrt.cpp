// bt_winrt.cpp - Windows' Bluetooth radio for the Mac's emulated controller (bt_host.hpp, make_winrt_backend), through
// WinRT's Windows.Devices.Bluetooth like any desktop app: Windows keeps the radio, its own devices stay connected.
//
// Every WinRT call runs on the backend's own MTA worker thread (calls from the controller are queued to it and never
// block); WinRT's event handlers run on its thread pool. Results go back to the controller's thread through `post`.
//
// Advertisements: BluetoothLEAdvertisementWatcher. Connections: BluetoothLEDevice + GattSession (MaintainConnection), one
// worker thread per connection so a slow device (discovery can take seconds) never holds up the scan or other devices;
// WinRT calls are made blocking (.get(), allowed on an MTA thread) on that thread, one at a time, like ATT itself.
// Closing a connection cancels the call in flight. The GATT database is read uncached when the connection opens; services
// Windows keeps for itself (HID over GATT, ...: AccessDenied) are left out. Pairing is Windows' own (Settings).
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
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "wsm/devices/bluetooth/bt_host.hpp"

namespace wsm::devices::bt {
namespace {

namespace wb = winrt::Windows::Devices::Bluetooth;
namespace wba = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace wbg = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace wf = winrt::Windows::Foundation;
namespace ws = winrt::Windows::Storage::Streams;

std::vector<uint8_t> to_bytes(const ws::IBuffer& b) {
    std::vector<uint8_t> v;
    if (!b) return v;
    v.resize(b.Length());
    if (!v.empty()) ws::DataReader::FromBuffer(b).ReadBytes(winrt::array_view<uint8_t>(v));
    return v;
}

ws::IBuffer to_buffer(const std::vector<uint8_t>& v) {
    ws::DataWriter w;
    w.WriteBytes(winrt::array_view<const uint8_t>(v));
    return w.DetachBuffer();
}

Uuid to_uuid(const winrt::guid& g) { return Uuid::from_guid(g.Data1, g.Data2, g.Data3, g.Data4); }

// A GATT status as the ATT error macOS gets.
uint8_t att_status(wbg::GattCommunicationStatus st, const wf::IReference<uint8_t>& protocol_error) {
    switch (st) {
    case wbg::GattCommunicationStatus::Success: return 0;
    case wbg::GattCommunicationStatus::ProtocolError: return protocol_error ? protocol_error.Value() : uint8_t{0x0E};
    case wbg::GattCommunicationStatus::AccessDenied: return 0x08;   // Insufficient Authorization
    default: return 0x0E;                                           // Unreachable: Unlikely Error
    }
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


// One connection: its WinRT objects live on (and are only touched from) its own worker thread. Owned by the backend's
// worker thread, which is also where it is destroyed: ~Link drains and joins its thread, never from that thread itself.
struct Link {
    uint64_t token = 0;
    Address addr;
    std::atomic<bool> closing{false};
    std::mutex op_mu;
    wf::IAsyncInfo op{nullptr};   // the WinRT call in flight, cancelled by close

    // worker thread only
    wb::BluetoothLEDevice dev{nullptr};
    wbg::GattSession session{nullptr};
    std::vector<wbg::GattDeviceService> services;
    std::vector<wbg::GattCharacteristic> chars;         // ref = index + 1
    std::vector<wbg::GattDescriptor> descs;             // ref = kDescRef | index
    std::map<size_t, winrt::event_token> value_handlers;   // char index -> ValueChanged
    winrt::event_token status_handler{};

    Worker worker;   // last: destroyed (drained and joined) first

    static constexpr uint32_t kDescRef = 0x80000000u;

    // Runs one asynchronous WinRT call to completion; close() cancels it (it then throws).
    template <class Async> auto wait(Async async) {
        {
            std::lock_guard<std::mutex> lk(op_mu);
            op = async;
        }
        struct Clear {
            Link* l;
            ~Clear() {
                std::lock_guard<std::mutex> lk(l->op_mu);
                l->op = nullptr;
            }
        } clear{this};
        if (closing) async.Cancel();
        return async.get();
    }
    void cancel() {
        closing = true;
        std::lock_guard<std::mutex> lk(op_mu);
        if (op) {
            try {
                op.Cancel();
            } catch (...) {
            }
        }
    }
    // worker thread
    void release() {
        for (auto& [i, t] : value_handlers) {
            try {
                chars[i].ValueChanged(t);
            } catch (...) {
            }
        }
        value_handlers.clear();
        if (dev && status_handler) {
            try {
                dev.ConnectionStatusChanged(status_handler);
            } catch (...) {
            }
        }
        for (auto& s : services) {
            try {
                s.Close();
            } catch (...) {
            }
        }
        services.clear();
        chars.clear();
        descs.clear();
        try {
            if (session) session.Close();
        } catch (...) {
        }
        try {
            if (dev) dev.Close();
        } catch (...) {
        }
        session = nullptr;
        dev = nullptr;
    }
};

class WinRtBackend;

// What WinRT event handlers (thread pool) hold instead of the backend: a handler running while the backend goes away
// finds it gone instead of using a destroyed object (revoking a handler does not wait for one in flight).
struct Alive {
    std::mutex mu;
    WinRtBackend* self = nullptr;
    void lost(uint64_t token);
};

class WinRtBackend final : public BleBackend {
public:
    WinRtBackend(std::function<void(ControllerTask)> post, std::function<void(std::string)> note)
        : post_(std::move(post)), note_(std::move(note)), alive_(std::make_shared<Alive>()) {
        alive_->self = this;
    }
    ~WinRtBackend() override {
        {
            std::lock_guard<std::mutex> lk(alive_->mu);
            alive_->self = nullptr;
        }
        worker_.run([this] {
            stop_watcher();
            for (auto& [t, l] : links_) close(l);
            links_.clear();   // each ~Link drains and joins its own worker
        });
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

    void connect(uint64_t token, const Address& a) override {
        worker_.run([this, token, a] {
            auto l = std::make_unique<Link>();
            l->token = token;
            l->addr = a;
            Link* p = l.get();
            links_[token] = std::move(l);
            p->worker.run([this, p] { open(*p); });
        });
    }
    void disconnect(uint64_t token) override {
        worker_.run([this, token] {
            auto it = links_.find(token);
            if (it == links_.end()) return;
            auto l = std::move(it->second);
            links_.erase(it);
            close(l);
        });
    }
    void read(uint64_t token, uint32_t req, uint32_t ref) override {
        on_link(token, req, [this, req, ref](Link& l) {
            ws::IBuffer v{nullptr};
            uint8_t err = 0x01;   // Invalid Handle: a ref this connection never handed out
            if (auto c = characteristic(l, ref)) {
                auto r = l.wait(c.ReadValueAsync(wb::BluetoothCacheMode::Uncached));
                err = att_status(r.Status(), r.ProtocolError());
                v = r.Value();
            } else if (auto d = descriptor(l, ref)) {
                auto r = l.wait(d.ReadValueAsync(wb::BluetoothCacheMode::Uncached));
                err = att_status(r.Status(), r.ProtocolError());
                v = r.Value();
            }
            result(l, req, err, err ? std::vector<uint8_t>{} : to_bytes(v));
        });
    }
    void write(uint64_t token, uint32_t req, uint32_t ref, std::vector<uint8_t> value, bool with_response) override {
        on_link(token, req, [this, req, ref, value = std::move(value), with_response](Link& l) {
            uint8_t err = 0x01;
            if (auto c = characteristic(l, ref)) {
                const auto opt = with_response ? wbg::GattWriteOption::WriteWithResponse : wbg::GattWriteOption::WriteWithoutResponse;
                auto r = l.wait(c.WriteValueWithResultAsync(to_buffer(value), opt));
                err = att_status(r.Status(), r.ProtocolError());
            } else if (auto d = descriptor(l, ref)) {
                auto r = l.wait(d.WriteValueWithResultAsync(to_buffer(value)));
                err = att_status(r.Status(), r.ProtocolError());
            }
            if (req) result(l, req, err, {});   // a write command (req 0) has no answer
        });
    }
    void subscribe(uint64_t token, uint32_t req, uint32_t char_ref, uint16_t cccd) override {
        on_link(token, req, [this, req, char_ref, cccd](Link& l) {
            auto c = characteristic(l, char_ref);
            if (!c) {
                result(l, req, 0x01, {});
                return;
            }
            const size_t i = char_ref - 1;
            if (cccd && !l.value_handlers.count(i)) {
                l.value_handlers[i] = c.ValueChanged([post = post_, token = l.token, char_ref](
                                                         const wbg::GattCharacteristic&, const wbg::GattValueChangedEventArgs& e) {
                    post([token, char_ref, v = to_bytes(e.CharacteristicValue())](Controller& ctl) {
                        ctl.on_value(token, char_ref, v, GetTickCount64());
                    });
                });
            }
            const auto want = cccd == 2   ? wbg::GattClientCharacteristicConfigurationDescriptorValue::Indicate
                              : cccd == 1 ? wbg::GattClientCharacteristicConfigurationDescriptorValue::Notify
                                          : wbg::GattClientCharacteristicConfigurationDescriptorValue::None;
            auto r = l.wait(c.WriteClientCharacteristicConfigurationDescriptorWithResultAsync(want));
            result(l, req, att_status(r.Status(), r.ProtocolError()), {});
        });
    }

private:
    // ---- connections ----

    // worker_ thread: closes a connection on its own thread (cancelling what it is waiting for).
    // The caller then drops the Link, which waits for its thread (the cancelled call returns at once).
    void close(const std::unique_ptr<Link>& l) {
        l->cancel();
        l->worker.run([p = l.get()] { p->release(); });
    }
    // worker_ thread: Windows lost the link.
    void lost(uint64_t token) {
        auto it = links_.find(token);
        if (it == links_.end()) return;   // already closed (by macOS)
        auto l = std::move(it->second);
        links_.erase(it);
        close(l);
        post_([token](Controller& c) { c.on_disconnected(token, hci::kConnectionTimeout, GetTickCount64()); });
    }

    // Runs a GATT job on a connection's thread; a connection that is gone answers Unlikely Error, so every request
    // gets its one result.
    void on_link(uint64_t token, uint32_t req, std::function<void(Link&)> job) {
        worker_.run([this, token, req, job = std::move(job)] {
            auto it = links_.find(token);
            if (it == links_.end()) {
                if (req) post_([token, req](Controller& c) { c.on_gatt_result(token, req, 0x0E, {}, GetTickCount64()); });
                return;
            }
            Link* l = it->second.get();   // its jobs end before it is destroyed (~Link drains its queue)
            l->worker.run([this, l, req, job] {
                try {
                    if (l->closing || !l->dev) throw winrt::hresult_canceled();
                    job(*l);
                } catch (...) {
                    if (req) result(*l, req, 0x0E, {});
                }
            });
        });
    }
    void result(Link& l, uint32_t req, uint8_t err, std::vector<uint8_t> v) {
        post_([token = l.token, req, err, v = std::move(v)](Controller& c) { c.on_gatt_result(token, req, err, v, GetTickCount64()); });
    }
    static wbg::GattCharacteristic characteristic(Link& l, uint32_t ref) {
        if (ref == 0 || (ref & Link::kDescRef) || ref > l.chars.size()) return nullptr;
        return l.chars[ref - 1];
    }
    static wbg::GattDescriptor descriptor(Link& l, uint32_t ref) {
        if (!(ref & Link::kDescRef) || (ref & ~Link::kDescRef) >= l.descs.size()) return nullptr;
        return l.descs[ref & ~Link::kDescRef];
    }

    // The connection's thread: open the device and read its GATT database; reports on_connected exactly once.
    void open(Link& l) {
        GattTree tree;
        uint8_t st = hci::kConnectionFailedEstablish;
        try {
            st = discover(l, tree);
        } catch (...) {
            st = hci::kConnectionFailedEstablish;
        }
        if (st != hci::kOk || l.closing) {
            l.release();
            tree.clear();
            if (st == hci::kOk) st = hci::kConnectionFailedEstablish;
        }
        post_([token = l.token, st, tree = std::move(tree)](Controller& c) { c.on_connected(token, st, tree, GetTickCount64()); });
        if (st != hci::kOk) return;
        // the link dropping later: macOS hears Connection Timeout, and the connection is closed here too. Watched only
        // now, so macOS always hears of the connection before it hears of its end.
        try {
            l.status_handler = l.dev.ConnectionStatusChanged([alive = alive_, token = l.token](const wb::BluetoothLEDevice& d, const wf::IInspectable&) {
                if (d.ConnectionStatus() == wb::BluetoothConnectionStatus::Disconnected) alive->lost(token);
            });
            if (l.dev.ConnectionStatus() == wb::BluetoothConnectionStatus::Disconnected) alive_->lost(l.token);
        } catch (...) {
            alive_->lost(l.token);
        }
    }
    uint8_t discover(Link& l, GattTree& tree) {
        const auto type = l.addr.type ? wb::BluetoothAddressType::Random : wb::BluetoothAddressType::Public;
        l.dev = l.wait(wb::BluetoothLEDevice::FromBluetoothAddressAsync(l.addr.value, type));
        if (!l.dev) {
            note_("a device the Mac connects to is not known to Windows (out of range?)");
            return hci::kConnectionFailedEstablish;
        }
        // keep the link up while macOS has it open (Windows otherwise drops idle GATT connections)
        l.session = l.wait(wbg::GattSession::FromDeviceIdAsync(l.dev.BluetoothDeviceId()));
        if (l.session) l.session.MaintainConnection(true);
        auto sr = l.wait(l.dev.GetGattServicesAsync(wb::BluetoothCacheMode::Uncached));
        if (sr.Status() != wbg::GattCommunicationStatus::Success) return hci::kConnectionFailedEstablish;
        size_t hidden = 0;
        for (const auto& svc : sr.Services()) {
            l.services.push_back(svc);
            auto cr = l.wait(svc.GetCharacteristicsAsync(wb::BluetoothCacheMode::Uncached));
            if (cr.Status() != wbg::GattCommunicationStatus::Success) {
                hidden++;   // AccessDenied: a service Windows keeps for itself
                continue;
            }
            GattServiceInfo si;
            si.uuid = to_uuid(svc.Uuid());
            for (const auto& ch : cr.Characteristics()) {
                GattCharacteristicInfo ci;
                ci.uuid = to_uuid(ch.Uuid());
                ci.props = static_cast<uint8_t>(static_cast<uint32_t>(ch.CharacteristicProperties()) & 0xFF);   // Core numbering
                l.chars.push_back(ch);
                ci.ref = static_cast<uint32_t>(l.chars.size());
                auto dr = l.wait(ch.GetDescriptorsAsync(wb::BluetoothCacheMode::Uncached));
                if (dr.Status() == wbg::GattCommunicationStatus::Success) {
                    for (const auto& d : dr.Descriptors()) {
                        l.descs.push_back(d);
                        ci.descriptors.push_back({to_uuid(d.Uuid()), Link::kDescRef | static_cast<uint32_t>(l.descs.size() - 1)});
                    }
                }
                si.characteristics.push_back(std::move(ci));
            }
            tree.push_back(std::move(si));
        }
        if (hidden) note_(std::to_string(hidden) + " GATT service(s) of a device are reserved by Windows (HID, ...) and not shown to the Mac");
        return hci::kOk;
    }

    friend struct Alive;

    // ---- advertisements ----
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
    std::map<uint64_t, std::unique_ptr<Link>> links_;         // worker thread only
    std::shared_ptr<Alive> alive_;
    winrt::event_token received_{}, stopped_{};
    Worker worker_;   // last: destroyed first, after its queue is drained
};

void Alive::lost(uint64_t token) {
    std::lock_guard<std::mutex> lk(mu);
    if (self) self->worker_.run([s = self, token] { s->lost(token); });
}

} // namespace

std::unique_ptr<BleBackend> make_winrt_backend(std::function<void(ControllerTask)> post, std::function<void(std::string)> note) {
    return std::make_unique<WinRtBackend>(std::move(post), std::move(note));
}

} // namespace wsm::devices::bt
