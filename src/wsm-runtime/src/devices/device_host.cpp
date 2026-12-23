// device_host.cpp - see include/wsm/devices/device_host.hpp.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

#include "wsm/event_log.hpp"
#include "wsm/bus/bus_connect.hpp"
#include "wsm/bus/host_bus.hpp"
#include "wsm/bus/win_transport.hpp"
#include "wsm/devices/audio/wasapi.hpp"
#include "wsm/devices/bluetooth/bt_host.hpp"
#include "wsm/devices/camera/mf_camera.hpp"
#include "wsm/devices/device_host.hpp"
#include "wsm/devices/input/raw_input.hpp"
#include "wsm/devices/link_lifetime.hpp"
#include "wsm/devices/status/host_status.hpp"
#include "wsm/devices/window/window_link.hpp"

namespace wsm::devices {
namespace {

uint64_t qpc_ns() {
    static const LONGLONG f = [] {
        LARGE_INTEGER x;
        QueryPerformanceFrequency(&x);
        return x.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart / f) * 1000000000ull + static_cast<uint64_t>(c.QuadPart % f) * 1000000000ull / static_cast<uint64_t>(f);
}

std::wstring widen(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? static_cast<size_t>(n - 1) : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

// `qemu-system-x86_64 -device help`, cached per binary (it takes ~1 s). Empty if QEMU cannot be run.
std::string qemu_device_help(const std::string& root) {
    static std::mutex mu;
    static std::string cached_for, cached;
    const std::string exe = root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\qemu-system-x86_64.exe";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExA(exe.c_str(), GetFileExInfoStandard, &a)) return {};
    const std::string key = exe + "|" + std::to_string(a.ftLastWriteTime.dwLowDateTime) + std::to_string(a.ftLastWriteTime.dwHighDateTime);
    std::lock_guard<std::mutex> lk(mu);
    if (key == cached_for) return cached;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    std::string cmd = "\"" + exe + "\" -nodefaults -machine none -device help";
    std::string out;
    if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(wr);
        wr = nullptr;
        char buf[4096];
        DWORD n = 0;
        while (out.size() < (4u << 20) && ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (wr) CloseHandle(wr);
    CloseHandle(rd);
    cached_for = key;
    cached = out;
    return out;
}

} // namespace

struct DeviceHost::Impl : input::HidSink {
    std::string root, vm;
    mutable std::mutex mu;                // settings, status, queue, maps below
    DeviceSettings settings;
    std::string last_error;
    std::vector<std::string> chan_lines;  // open bus channels, refreshed each second by the bus thread (status())
    bus::mem::Settings mem_settings;      // adaptive memory: what the host block says
    std::string mem_json;                 // the last state (bus thread, each second); empty = bus not open
    std::string started_release;          // balloon= of the QEMU qemu_args() last built ("" = no wsm-bus-pci); under mu
    bool ram_shared = true;               // guest RAM is a shared section (vm.toml, read by qemu_args()); under mu
    bus::connect::State bus_state;        // why the bus is (not) open; under mu
    std::function<std::string()> bus_name;   // the device name= in the running VM's vm.toml ("" = none); under mu
    std::atomic<bool> th_done{false};     // the bus thread has returned (only on quit): vm_running may start a new one
    std::function<uint32_t()> qemu_pid;   // set once by wsmd before the bus thread starts
    // The links QEMU's virtual devices open (camera mailbox, Bluetooth link): made by qemu_args() before QEMU starts, kept
    // until `links` says (link_lifetime.hpp). Swapped under `mu` (status() reads them), destroyed outside it.
    std::unique_ptr<camera::UvcFeeder> uvc;
    std::unique_ptr<bt::BtHost> bt;       // the Mac's emulated Bluetooth controller (wsm-bt)
    LinkLifetime links;                   // under mu
    bool bt_adopt_tried = false;          // this run of QEMU: wsmd already tried to make a missing link; under mu
    // Shared: copied under `mu` and called outside it (InputHost calls back into the sink, which takes `mu`).
    std::shared_ptr<input::InputHost> input_host;
    HANDLE wake_h = nullptr;              // a duplicate of the bus doorbell event (under `mu`): wakes the bus thread

    // bus thread
    std::thread th;
    std::atomic<bool> quit{false};
    std::atomic<bool> bus_open{false}, session{false};
    bus::WinBusTransport transport;

    // Channels the bus thread announced, and what runs on them.
    enum class Kind { Speakers, Microphone, Camera, Hid, Status, Window };
    struct Chan {
        Chan(Kind k = Kind::Status, std::wstring e = {}) : kind(k), endpoint(std::move(e)) {}
        Kind kind;
        std::wstring endpoint;            // audio endpoint id / camera symbolic link
        std::unique_ptr<audio::AudioChannelRunner> audio;
        std::unique_ptr<camera::CameraChannelRunner> cam;
        int hid_handle = -1;
        bool open = false;
        std::string last_status;
    };
    std::map<uint32_t, Chan> chans;       // bus thread only

    // HID sink -> bus thread (InputHost calls from its own threads; HostBus is single-threaded).
    struct Op {
        enum { Add, Remove, Report } what;
        int handle;
        std::vector<uint8_t> data;        // announce descriptor or report
        input::InputDevice dev;
        uint64_t when = 0;
    };
    std::deque<Op> ops;
    int next_handle = 1;
    std::map<int, uint32_t> handle_chan;  // bus thread only

    Impl(std::string r, std::string v) : root(std::move(r)), vm(std::move(v)) {}

    void wake() {   // `mu` held
        if (wake_h) SetEvent(wake_h);   // run_once() returns and drains the queue
    }
    std::shared_ptr<input::InputHost> input() const {
        std::lock_guard<std::mutex> lk(mu);
        return input_host;
    }

    // ---- HidSink (InputHost threads) ----
    int add(const input::InputDevice& dev, std::span<const uint8_t> announce) override {
        std::lock_guard<std::mutex> lk(mu);
        int h = next_handle++;
        ops.push_back({Op::Add, h, std::vector<uint8_t>(announce.begin(), announce.end()), dev});
        wake();
        return h;
    }
    void remove(int handle) override {
        std::lock_guard<std::mutex> lk(mu);
        ops.push_back({Op::Remove, handle, {}, {}});
        wake();
    }
    void report(int handle, std::span<const uint8_t> r, uint64_t when) override {
        std::lock_guard<std::mutex> lk(mu);
        if (ops.size() > 512) {   // the Mac is not reading (asleep, kext gone): keep the newest state
            for (auto it = ops.begin(); it != ops.end(); ++it)
                if (it->what == Op::Report) { ops.erase(it); break; }
        }
        ops.push_back({Op::Report, handle, std::vector<uint8_t>(r.begin(), r.end()), {}, when});
        wake();
    }

    // ---- bus thread ----
    void announce_all(bus::HostBus& hb) {
        DeviceSettings s;
        {
            std::lock_guard<std::mutex> lk(mu);
            s = settings;
        }
        if (s.audio.enabled) {
            auto pick = [&](bool capture, const std::string& want) -> const audio::EndpointInfo* {
                static thread_local std::vector<audio::EndpointInfo> list;
                list = audio::list_endpoints(capture);
                std::vector<std::string> names;
                for (auto& e : list) names.push_back(e.name);
                std::string n = pick_by_name(want, names);
                for (auto& e : list)
                    if (n.empty() ? e.is_default : e.name == n) return &e;
                return nullptr;
            };
            auto add_audio = [&](bool capture, const audio::EndpointInfo* e) {
                if (!e) return;
                wsmbus_audio_desc d{};
                d.version = 1;
                d.host_rate = e->mix.rate;
                d.host_channels = e->mix.channels;
                d.flags = e->is_default ? WSMBUS_AUDIO_DESC_DEFAULT : 0;
                d.host_period_frames = e->mix.rate / 100;
                std::snprintf(d.endpoint, sizeof(d.endpoint), "%s", e->name.c_str());
                bus::DeviceSpec spec;
                spec.dev_class = capture ? WSMBUS_CLASS_AUDIO_IN : WSMBUS_CLASS_AUDIO_OUT;
                spec.name = capture ? "WSM Microphone" : "WSM Speakers";
                spec.descriptor.assign(reinterpret_cast<const uint8_t*>(&d), reinterpret_cast<const uint8_t*>(&d) + sizeof(d));
                spec.h2g_bytes = spec.g2h_bytes = 256 * 1024;
                int c = hb.announce(std::move(spec));
                if (c > 0) chans[static_cast<uint32_t>(c)] = Chan{capture ? Kind::Microphone : Kind::Speakers, e->id};
            };
            add_audio(false, pick(false, s.audio.output));
            if (s.audio.input != "off") add_audio(true, pick(true, s.audio.input));
        }
        if (s.camera.mode == "extension") {
            for (auto& c : camera::list_cameras()) {
                if (!(s.camera.device == "default" || input::lower(c.name) == input::lower(s.camera.device)) || c.formats.empty()) continue;
                bus::DeviceSpec spec;
                spec.dev_class = WSMBUS_CLASS_CAMERA;
                spec.name = "WSM Camera";
                spec.descriptor = camera::make_descriptor(c.name, c.formats);
                spec.h2g_bytes = 16u << 20;   // several 1080p NV12 images
                spec.g2h_bytes = 64 * 1024;
                int ch = hb.announce(std::move(spec));
                if (ch > 0) chans[static_cast<uint32_t>(ch)] = Chan{Kind::Camera, c.symbolic_link};
                break;
            }
        }
        if (s.wifi_status) {
            bus::DeviceSpec spec;
            spec.dev_class = WSMBUS_CLASS_STATUS;
            spec.name = "WSM Host Status";
            spec.h2g_bytes = spec.g2h_bytes = 16 * 1024;
            int ch = hb.announce(std::move(spec));
            if (ch > 0) chans[static_cast<uint32_t>(ch)] = Chan{Kind::Status, L""};
        }
        // Window pictures (docs/window-bus.md): offered whenever the bus is up, so the guest's wsm-winbus can replace
        // the ssh tunnel of window mode. It costs nothing until opened. WSM_WINDOW_BUS=0 turns the offer off.
        if (window_bus_enabled()) {
            const wsmbus_window_desc d = window::Link::descriptor();
            bus::DeviceSpec spec;
            spec.dev_class = WSMBUS_CLASS_WINDOW;
            spec.name = "WSM Windows";
            spec.descriptor.assign(reinterpret_cast<const uint8_t*>(&d), reinterpret_cast<const uint8_t*>(&d) + sizeof(d));
            spec.h2g_bytes = 64 * 1024;       // commands
            // Frames: a stream, so a picture bigger than the ring just goes through in pieces. 16 MiB holds a 1440p BGRA
            // picture whole (LZ4 and partial frames are much smaller). Announced last: when BAR1 (64 MiB) is short after
            // audio and camera, the offer fails and window mode keeps using ssh.
            spec.g2h_bytes = 16u << 20;
            int ch = hb.announce(std::move(spec));
            if (ch > 0) chans[static_cast<uint32_t>(ch)] = Chan{Kind::Window, L""};
        }
    }

    static bool window_bus_enabled() {
        char v[8]{};
        return !(GetEnvironmentVariableA("WSM_WINDOW_BUS", v, sizeof(v)) > 0 && v[0] == '0');
    }

    int32_t on_open(bus::HostBus& hb, uint32_t c, std::span<const uint8_t> params) {
        auto it = chans.find(c);
        if (it == chans.end()) return WSMBUS_E_NOENT;
        Chan& ch = it->second;
        auto notify = [&hb, c] { hb.notify(c); };
        switch (ch.kind) {
        case Kind::Speakers:
        case Kind::Microphone: {
            wsmbus_audio_open p{};
            if (params.size() < sizeof(p)) return WSMBUS_E_INVAL;
            std::memcpy(&p, params.data(), sizeof(p));
            if (ch.kind == Kind::Microphone && audio::microphone_consent_denied()) return WSMBUS_E_PERM;
            ch.audio = std::make_unique<audio::AudioChannelRunner>(
                ch.kind == Kind::Speakers ? audio::AudioChannelRunner::Direction::MacToWindows : audio::AudioChannelRunner::Direction::WindowsToMac,
                ch.endpoint, p, hb.tx(c), hb.rx(c), notify);
            int32_t rc = ch.audio->start();
            if (rc) ch.audio.reset();
            ch.open = rc == 0;
            return rc;
        }
        case Kind::Camera: {
            wsmbus_cam_open p{};
            if (params.size() < sizeof(p)) return WSMBUS_E_INVAL;
            std::memcpy(&p, params.data(), sizeof(p));
            ch.cam = std::make_unique<camera::CameraChannelRunner>(ch.endpoint, p, hb.tx(c), hb.rx(c), notify);
            int32_t rc = ch.cam->start();
            if (rc) ch.cam.reset();
            ch.open = rc == 0;
            return rc;
        }
        case Kind::Hid:
        case Kind::Status:
            ch.open = true;
            ch.last_status.clear();
            return 0;
        case Kind::Window: {
            wsmbus_window_open p{};
            if (params.size() < sizeof(p)) return WSMBUS_E_INVAL;
            std::memcpy(&p, params.data(), sizeof(p));
            if (p.version < 1) return WSMBUS_E_VERSION;
            // The rings are formatted by the host at announce; the client (WinshotClient) starts a session with begin().
            window::link().attach(hb.tx(c), hb.rx(c), notify);
            ch.open = true;
            return 0;
        }
        }
        return WSMBUS_E_INVAL;
    }

    void on_close(uint32_t c) {
        auto it = chans.find(c);
        if (it == chans.end()) return;
        if (it->second.audio) it->second.audio->stop();
        if (it->second.cam) it->second.cam->stop();
        if (it->second.kind == Kind::Window && it->second.open) window::link().detach();
        it->second.audio.reset();
        it->second.cam.reset();
        it->second.open = false;
    }

    void drain_ops(bus::HostBus& hb) {
        std::deque<Op> todo;
        {
            std::lock_guard<std::mutex> lk(mu);
            todo.swap(ops);
        }
        for (auto& op : todo) {
            if (op.what == Op::Add) {
                bus::DeviceSpec spec;
                spec.dev_class = WSMBUS_CLASS_HID;
                spec.dev_id = static_cast<uint32_t>(op.handle);
                spec.name = op.dev.name.empty() ? std::string(input::kind_name(op.dev.kind)) : op.dev.name;
                spec.descriptor = std::move(op.data);
                spec.h2g_bytes = 64 * 1024;
                spec.g2h_bytes = 16 * 1024;
                int c = hb.announce(std::move(spec));
                if (c > 0) {
                    handle_chan[op.handle] = static_cast<uint32_t>(c);
                    Chan ch{Kind::Hid, L""};
                    ch.hid_handle = op.handle;
                    chans[static_cast<uint32_t>(c)] = std::move(ch);
                }
            } else if (op.what == Op::Remove) {
                auto it = handle_chan.find(op.handle);
                if (it == handle_chan.end()) continue;
                hb.remove(it->second);
                chans.erase(it->second);
                handle_chan.erase(it);
            } else {
                auto it = handle_chan.find(op.handle);
                if (it == handle_chan.end()) continue;
                bus::Ring* r = hb.tx(it->second);   // null until the kext opened the channel
                if (r && r->write(WSMBUS_HID_INPUT, 0, 0, op.when, op.data) == 0) hb.notify(it->second);
            }
        }
    }

    // Guest -> host traffic that no runner reads: HID output reports (rumble, LEDs).
    void read_hid_output(bus::HostBus& hb, uint32_t c) {
        auto it = chans.find(c);
        if (it == chans.end() || it->second.kind != Kind::Hid) return;
        bus::Ring* rx = hb.rx(c);
        if (!rx) return;
        bus::Frame f;
        while (rx->peek(f) == 1) {
            if (f.hdr.type == WSMBUS_HID_OUTPUT)
                if (auto ih = input()) ih->output(it->second.hid_handle, std::span<const uint8_t>(f.payload, f.hdr.len));
            rx->consume();
        }
    }

    void send_status(bus::HostBus& hb) {
        for (auto& [c, ch] : chans) {
            if (ch.kind != Kind::Status || !ch.open) continue;
            std::string js = status::status_json(status::read_wifi_status());
            if (js == ch.last_status) continue;
            bus::Ring* r = hb.tx(c);
            if (r && r->write(WSMBUS_STATUS_JSON, 0, 0, qpc_ns(), std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(js.data()), js.size())) == 0) {
                ch.last_status = js;
                hb.notify(c);
            }
        }
    }

    // "speakers: 0 underruns, drift +12 ppm, buffer 1030 frames" for each open audio channel; "camera (bus): open".
    void publish_lines() {
        std::vector<std::string> lines;
        for (auto& [c, ch] : chans) {
            if (!ch.open) continue;
            if (ch.audio) {
                const audio::BridgeStats st = ch.audio->stats();
                char b[160];
                std::snprintf(b, sizeof(b), "%s: %llu underruns, %llu overruns, drift %+.0f ppm, buffer %.0f frames",
                              ch.kind == Kind::Speakers ? "speakers" : "microphone", static_cast<unsigned long long>(st.underruns),
                              static_cast<unsigned long long>(st.overruns), st.ppm, st.fill);
                lines.emplace_back(b);
            } else if (ch.kind == Kind::Camera) {
                lines.emplace_back("camera (bus): open");
            } else if (ch.kind == Kind::Status) {
                lines.emplace_back("status: open");
            } else if (ch.kind == Kind::Window) {
                const window::Link::Stats st = window::link().stats();
                char b[160];
                std::snprintf(b, sizeof(b), "windows (bus): open, %llu sessions, %llu MB from the Mac",
                              static_cast<unsigned long long>(st.sessions), static_cast<unsigned long long>(st.bytes_in >> 20));
                lines.emplace_back(b);
            }
        }
        std::lock_guard<std::mutex> lk(mu);
        chan_lines = std::move(lines);
    }

    static uint32_t session_of(DWORD pid) {
        DWORD s = 0;
        return pid && ProcessIdToSessionId(pid, &s) ? static_cast<uint32_t>(s) : bus::connect::kNoSession;
    }
    uint32_t current_qemu_pid() {
        std::function<uint32_t()> f;
        {
            std::lock_guard<std::mutex> lk(mu);
            f = qemu_pid;
        }
        return f ? f() : 0;
    }
    // the device's name= from the running VM's arguments, else this VM's id
    std::string current_bus_name(bool& from_args) {
        std::function<std::string()> f;
        {
            std::lock_guard<std::mutex> lk(mu);
            f = bus_name;
        }
        std::string n = f ? f() : std::string();
        from_args = !n.empty();
        return n.empty() ? vm : n;
    }
    void set_bus_state(const bus::connect::State& st) {
        std::lock_guard<std::mutex> lk(mu);
        bus_state = st;
    }
    void nap(uint32_t ms) {
        for (uint32_t i = 0; i < ms / 100 && !quit; i++) Sleep(100);
    }

    // Opens the bus for as long as macOS runs (docs/wsm-bus.md, bus_connect.hpp): retries for ever, takes the name from
    // the VM's arguments, tries QEMU's session when it is another one, and lets go when QEMU restarts.
    void bus_thread() {
        bus::connect::State st;
        st.own_session = session_of(GetCurrentProcessId());
        uint32_t tries = 0;
        while (!quit) {
            st.name = current_bus_name(st.name_from_args);
            st.qemu_pid = current_qemu_pid();
            st.qemu_session = session_of(st.qemu_pid);
            st.phase = bus::connect::Phase::Opening;
            unsigned long err = ERROR_FILE_NOT_FOUND;
            for (const auto& base : bus::connect::object_bases(st.name, st.own_session, st.qemu_session)) {
                st.object = base + "shm";
                err = transport.open_base(widen(base));
                if (!err) break;
            }
            if (err) {   // QEMU not up yet, built without wsm-bus-pci, another name, another session
                st.error = err;
                st.tries = ++tries;
                set_bus_state(st);
                nap(bus::connect::retry_delay_ms(tries - 1, false));
                continue;
            }
            bus_open = true;
            {
                std::lock_guard<std::mutex> lk(mu);
                DuplicateHandle(GetCurrentProcess(), transport.doorbell_event(), GetCurrentProcess(), &wake_h, 0, FALSE, DUPLICATE_SAME_ACCESS);
            }
            bus::HostBus::Callbacks cb;
            bus::HostBus* hbp = nullptr;
            cb.on_open = [&](uint32_t c, std::span<const uint8_t> p) { return on_open(*hbp, c, p); };
            cb.on_close = [&](uint32_t c, int32_t) { on_close(c); };
            cb.on_session = [&](bool up) { session = up; };
            cb.on_data = [&](uint32_t c) {
                auto it = chans.find(c);
                if (it != chans.end() && it->second.kind == Kind::Window) window::link().on_data();
                else read_hid_output(*hbp, c);
            };
            bus::HostBus hb(transport, qpc_ns, cb);
            hbp = &hb;
            chans.clear();
            handle_chan.clear();
            if (hb.attach(static_cast<uint32_t>(GetTickCount64() & 0x7FFFFFFF) | 1u) != 0) {
                transport.close();
                bus_open = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (wake_h) CloseHandle(wake_h);
                    wake_h = nullptr;
                    last_error = "the WSM bus memory is too small or unreadable";
                }
                st.phase = bus::connect::Phase::AttachFailed;
                st.error = 0;
                st.tries = ++tries;
                set_bus_state(st);
                nap(bus::connect::retry_delay_ms(tries, true));   // try again: it used to give up here for good
                continue;
            }
            tries = 0;
            st.phase = bus::connect::Phase::Open;
            st.error = 0;
            st.tries = 0;
            set_bus_state(st);
            const uint32_t pid_at_open = st.qemu_pid;
            int pid_changed = 0;
            announce_all(hb);
            if (!input()) {   // input devices are announced through the sink as InputHost finds them
                bool enabled;
                std::vector<input::InputRule> rules;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    enabled = settings.input.enabled;
                    rules = settings.input.rules;
                }
                if (enabled) {
                    auto ih = std::make_shared<input::InputHost>(*this, rules);
                    if (ih->start() == 0) {   // outside `mu`: start() already announces devices through the sink
                        std::lock_guard<std::mutex> lk(mu);
                        input_host = ih;
                    } else {
                        std::lock_guard<std::mutex> lk(mu);
                        last_error = "Raw Input could not start; input devices are not shared";
                    }
                }
            }
            ULONGLONG last_status = 0, last_lines = 0, last_mem = 0;
            mem_fresh.reset();
            while (!quit) {
                if (hb.run_once(50) < 0) break;   // corrupt control ring: start over with a new epoch
                drain_ops(hb);
                if (GetTickCount64() - last_status > 5000) {
                    last_status = GetTickCount64();
                    send_status(hb);
                }
                if (GetTickCount64() - last_lines > 1000) {
                    last_lines = GetTickCount64();
                    publish_lines();
                }
                if (GetTickCount64() - last_mem > 1000) {
                    last_mem = GetTickCount64();
                    update_memory();
                    // QEMU gone or replaced (twice in a row: a pid file being rewritten is not a restart): let go of its
                    // objects, or a new QEMU's wsm-bus-pci finds the name taken; then connect to the new one
                    pid_changed = pid_at_open && current_qemu_pid() != pid_at_open ? pid_changed + 1 : 0;
                    if (pid_changed >= 2) break;
                }
            }
            for (auto& [c, ch] : chans) on_close(c);
            publish_lines();
            hb.detach();
            {
                std::lock_guard<std::mutex> lk(mu);
                if (wake_h) CloseHandle(wake_h);
                wake_h = nullptr;
            }
            {
                std::lock_guard<std::mutex> lk(mu);
                mem_json.clear();
            }
            transport.close();
            bus_open = session = false;
            if (qemu_h) CloseHandle(qemu_h);
            qemu_h = nullptr;
            qemu_h_pid = 0;
        }
        st.phase = bus::connect::Phase::Idle;
        set_bus_state(st);
        th_done = true;
    }

    // Adaptive memory, once a second while the bus is open (docs/adaptive-memory.md).
    bus::mem::Freshness mem_fresh;        // bus thread only
    bus::mem::ReleaseCheck mem_check;     // bus thread only
    bus::mem::StaleTrim mem_stale;        // bus thread only
    HANDLE qemu_h = nullptr;              // bus thread only: QEMU, opened for PROCESS_QUERY_LIMITED_INFORMATION
    DWORD qemu_h_pid = 0;

    // QEMU's working set and private bytes in MiB; false when QEMU is not running or cannot be read.
    bool qemu_memory(uint64_t& ws_mib, uint64_t& private_mib) {
        std::function<uint32_t()> f;
        {
            std::lock_guard<std::mutex> lk(mu);
            f = qemu_pid;
        }
        const DWORD pid = f ? f() : 0;
        if (pid != qemu_h_pid) {
            if (qemu_h) CloseHandle(qemu_h);
            mem_check.reset();   // another QEMU (a restart, or a clone): a new baseline
            mem_stale.reset();
            qemu_h = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
            qemu_h_pid = pid;
        }
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (!qemu_h || !GetProcessMemoryInfo(qemu_h, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) return false;
        ws_mib = pmc.WorkingSetSize >> 20;
        private_mib = pmc.PrivateUsage >> 20;
        return true;
    }

    // The Mac stopped reporting: trim QEMU's working set once to `to_mib` (bus::mem::StaleTrim decides how far). A hard
    // maximum makes Windows trim at once; the old limits go straight back, so QEMU is never held to it: trimmed pages
    // sit on Windows' standby list and come back on their next touch.
    bool trim_qemu_working_set(uint64_t to_mib) {
        if (!qemu_h_pid) return false;
        HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, qemu_h_pid);
        if (!h) return false;
        SIZE_T mn = 0, mx = 0;
        DWORD fl = 0;
        bool ok = GetProcessWorkingSetSizeEx(h, &mn, &mx, &fl) != 0;
        if (ok) {
            const SIZE_T to = static_cast<SIZE_T>(to_mib) << 20;
            ok = SetProcessWorkingSetSizeEx(h, mn < to / 2 ? mn : to / 2, to,
                                            QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_ENABLE) != 0;
            SetProcessWorkingSetSizeEx(h, mn, mx, fl);
        }
        CloseHandle(h);
        return ok;
    }

    static std::string started_file(const std::string& root, const std::string& vm) {
        return root + "\\runtime\\config\\bus-started-" + vm + ".txt";
    }
    static void started_file_write(const std::string& root, const std::string& vm, const std::string& release) {
        std::ofstream f(started_file(root, vm), std::ios::binary | std::ios::trunc);
        f << release << "\n";
    }
    static uint64_t filetime_ms(const FILETIME& ft) {
        return ((static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 10000;
    }
    // balloon= of the running QEMU from the file qemu_args() left (see bus::mem::recover_started_release).
    std::string recover_started(HANDLE qemu) {
        FILETIME created{}, ex{}, kern{}, user{};
        if (!qemu || !GetProcessTimes(qemu, &created, &ex, &kern, &user)) return "";
        const std::string path = started_file(root, vm);
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa)) return "";
        std::ifstream f(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return bus::mem::recover_started_release(text, filetime_ms(fa.ftLastWriteTime), filetime_ms(created));
    }

    void update_memory() {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        GlobalMemoryStatusEx(&ms);
        PERFORMANCE_INFORMATION pi{};
        pi.cb = sizeof(pi);
        const uint64_t commit_mib = GetPerformanceInfo(&pi, sizeof(pi)) ? (uint64_t)pi.CommitTotal * pi.PageSize >> 20 : 0;
        bus::mem::Settings s;
        {
            std::lock_guard<std::mutex> lk(mu);
            s = mem_settings;
        }
        uint64_t ws_mib = 0, private_mib = 0;
        const bool have_qemu = qemu_memory(ws_mib, private_mib);
        std::string started;
        {
            std::lock_guard<std::mutex> lk(mu);
            started = started_release;
        }
        if (started.empty() && have_qemu) {   // wsmd restarted while the VM kept running: the file says what QEMU got
            started = recover_started(qemu_h);
            if (!started.empty()) {
                std::lock_guard<std::mutex> lk(mu);
                if (started_release.empty()) started_release = started;
            }
        }
        const auto host = bus::mem::make_host(s, ms.ullTotalPhys >> 20, ms.ullAvailPhys >> 20, ws_mib, qpc_ns(), started);
        bus::mem::write_host(transport.shm(), host);
        wsmbus_mem_guest g{};
        const bool have = bus::mem::read_guest(transport.shm(), g);
        const uint64_t age = have ? mem_fresh.age_ms(g, GetTickCount64()) : 0;
        if (have && have_qemu) {
            bus::mem::HostSample hs;
            hs.t_ms = GetTickCount64();
            hs.released_mib = g.released_mib;
            hs.qemu_ws_mib = ws_mib;
            hs.qemu_private_mib = private_mib;
            hs.pc_avail_mib = ms.ullAvailPhys >> 20;
            hs.pc_commit_mib = commit_mib;
            mem_check.add(hs);
        } else {
            mem_check.reset();
        }
        bus::mem::StaleInput si;
        si.t_ms = GetTickCount64();
        si.have_guest = have && have_qemu;
        si.age_ms = age;
        si.g = g;
        si.qemu_ws_mib = have_qemu ? ws_mib : 0;
        if (const uint64_t to = mem_stale.step(si)) mem_stale.applied(trim_qemu_working_set(to));
        bool shared;
        {
            std::lock_guard<std::mutex> lk(mu);
            shared = ram_shared;
        }
        std::string js = bus::mem::state_json(have, g, age, host, bus::mem::resolve_release(s.release, shared), mem_check.json(),
                                              mem_stale.json());
        std::lock_guard<std::mutex> lk(mu);
        mem_json = std::move(js);
    }

    void log(const std::string& line) const { wsm::core::LogTo(root, "runtime.log") << line << "\n"; }

    // The Bluetooth link: made, started and logged. Null when it could not be made (the reason is in runtime.log).
    std::unique_ptr<bt::BtHost> make_bt(const std::string& identity, const char* when) {
        auto b = std::make_unique<bt::BtHost>(vm, identity);
        if (b->create() != 0) {
            log(std::string("virtual devices: Bluetooth link Local\\WSM.Bt.") + vm + ".shm not made " + when + ": " + b->error() +
                " (macOS runs without the Bluetooth dongle)");
            return nullptr;
        }
        b->start();   // it must answer as soon as macOS's Bluetooth stack starts
        log(std::string("virtual devices: Bluetooth link Local\\WSM.Bt.") + vm + ".shm ready " + when +
            (b->reopened() ? " (kept the one QEMU still had)" : ""));
        return b;
    }

    // Each "is QEMU running" observation (vm_running, every 2 s): close links whose QEMU is gone (LinkLifetime), and
    // make the Bluetooth link if QEMU runs with wsm-bt but wsmd has none (wsmd restarted, or QEMU started without it:
    // its wsm-bt then plugs the dongle in as soon as the link appears).
    void links_tick(bool running) {
        std::unique_ptr<camera::UvcFeeder> old_uvc;
        std::unique_ptr<bt::BtHost> old_bt;
        bool adopt = false;
        std::string identity;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (links.tick(running, GetTickCount64())) {
                old_uvc = std::move(uvc);
                old_bt = std::move(bt);
            }
            if (!running) bt_adopt_tried = false;
            if (running && !bt && !bt_adopt_tried && settings.bluetooth.mode == "virtual") {
                bt_adopt_tried = true;   // once per run of QEMU
                adopt = true;
                identity = settings.bluetooth.identity;
            }
        }
        if (old_bt || old_uvc) log("virtual devices: links closed (macOS stopped)");
        old_uvc.reset();
        old_bt.reset();
        if (!adopt) return;
        std::string toml;
        {
            std::ifstream f(root + "\\runtime\\reims-ctl\\vms\\" + vm + "\\vm.toml", std::ios::binary);
            toml.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        if (toml.find("wsm-bt,") == std::string::npos) return;   // this QEMU has no dongle
        auto b = make_bt(identity, "while macOS runs");
        if (!b) return;
        std::lock_guard<std::mutex> lk(mu);
        if (bt) return;   // qemu_args() made one meanwhile
        bt = std::move(b);
        links.armed(GetTickCount64());
        links.tick(true, GetTickCount64());
    }

    void stop_all() {
        quit = true;
        std::shared_ptr<input::InputHost> ih;
        {
            std::lock_guard<std::mutex> lk(mu);
            ih = std::move(input_host);
        }
        if (ih) ih->stop();   // before the bus thread ends: no more sink calls
        if (th.joinable()) th.join();
        std::lock_guard<std::mutex> lk(mu);
        ops.clear();
    }
};

DeviceHost::DeviceHost(std::string root, std::string vm_name) : impl_(std::make_unique<Impl>(std::move(root), std::move(vm_name))) {}
DeviceHost::~DeviceHost() { impl_->stop_all(); }

void DeviceHost::set_settings(const DeviceSettings& s) {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->settings = s;
    }
    if (auto ih = impl_->input()) ih->set_rules(s.input.rules);
}

std::string DeviceHost::qemu_args(std::vector<std::string>* skipped) {
    Impl& m = *impl_;
    DeviceSettings s;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        s = m.settings;
    }
    // "auto" becomes a real balloon= here: trim-reset on WSM's shared-section RAM, discard on private RAM
    std::string vm_toml;
    {
        std::ifstream f(m.root + "\\runtime\\reims-ctl\\vms\\" + m.vm + "\\vm.toml", std::ios::binary);
        vm_toml.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    const bool shared = bus::mem::ram_is_shared(vm_toml);
    std::string release;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        m.ram_shared = shared;
        release = bus::mem::resolve_release(m.mem_settings.release, shared);
    }
    if (!s.bus_needed() && s.camera.mode != "uvc" && s.bluetooth.mode != "virtual" && release == "off") return {};
    const std::string help = qemu_device_help(m.root);
    // Fresh links for this start (the old QEMU is gone). The old ones go first: a section must be closed before one of the
    // same name is made afresh.
    {
        std::unique_ptr<camera::UvcFeeder> old_uvc;
        std::unique_ptr<bt::BtHost> old_bt;
        {
            std::lock_guard<std::mutex> lk(m.mu);
            old_uvc = std::move(m.uvc);
            old_bt = std::move(m.bt);
        }
    }
    std::unique_ptr<camera::UvcFeeder> uvc;
    if (s.camera.mode == "uvc" && device_help_has(help, "wsm-uvc")) {
        for (auto& c : camera::list_cameras()) {
            if (!(s.camera.device == "default" || input::lower(c.name) == input::lower(s.camera.device))) continue;
            auto f = std::make_unique<camera::UvcFeeder>(c.symbolic_link, m.vm, s.camera.transfer == "bulk");
            if (f->create() == 0) {
                f->start();
                uvc = std::move(f);
            }
            break;
        }
    }
    std::unique_ptr<bt::BtHost> bt;
    if (s.bluetooth.mode == "virtual" && device_help_has(help, "wsm-bt")) bt = m.make_bt(s.bluetooth.identity, "for this start");
    const bool uvc_ready = uvc != nullptr, bt_ready = bt != nullptr;
    {
        // They live until QEMU has come and gone (link_lifetime.hpp): QEMU opens them seconds from now.
        std::lock_guard<std::mutex> lk(m.mu);
        m.uvc = std::move(uvc);
        m.bt = std::move(bt);
        if (m.uvc || m.bt) m.links.armed(GetTickCount64());
        m.bt_adopt_tried = false;
    }
    std::string args = devices::qemu_args(s, m.vm, help, uvc_ready, skipped, release, bt_ready);
    {
        std::lock_guard<std::mutex> lk(m.mu);
        m.started_release = args.find("wsm-bus-pci") != std::string::npos ? release : "";
        Impl::started_file_write(m.root, m.vm, m.started_release);
    }
    return args;
}

void DeviceHost::vm_running(bool running) {
    Impl& m = *impl_;
    m.links_tick(running);   // first: the returns below are about the bus thread only
    if (running) {
        if (m.th.joinable()) {
            if (!m.th_done) return;   // running
            m.th.join();              // it returned: start it again below
        }
        bool bus_needed;
        std::string release;
        std::function<std::string()> name;
        {
            std::lock_guard<std::mutex> lk(m.mu);
            bus_needed = m.settings.bus_needed();
            release = m.mem_settings.release;
            name = m.bus_name;
        }
        // also when the VM's arguments have the device although wsmd's settings did not put it there
        if (!bus::connect::thread_wanted(bus_needed, release, name && !name().empty())) return;
        m.quit = false;
        m.th_done = false;
        m.th = std::thread([&m] { m.bus_thread(); });
    } else {
        m.stop_all();   // the bus; the links close when LinkLifetime says (links_tick above)
    }
}

void DeviceHost::set_vm_focused(bool focused) {
    if (auto ih = impl_->input()) ih->set_vm_focused(focused);
}

DeviceHost::Status DeviceHost::status() const {
    const Impl& m = *impl_;
    Status st;
    st.bus_open = m.bus_open;
    st.session = m.session;
    auto ih = m.input();
    std::lock_guard<std::mutex> lk(m.mu);
    st.last_error = m.last_error;
    st.devices = m.chan_lines;
    if (m.bt) st.devices.push_back(m.bt->status_line());
    if (m.uvc) st.devices.push_back("camera (uvc): " + std::to_string(m.uvc->images()) + " images, QEMU " + (m.uvc->qemu_alive() ? "reading" : "not reading"));
    if (ih)
        for (auto& d : ih->devices())
            st.devices.push_back(std::string(input::kind_name(d.dev.kind)) + " " + input::device_key(d.dev) + ": " + input::forward_name(d.forward));
    return st;
}

std::string DeviceHost::started_release() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->started_release;
}

void DeviceHost::set_memory_settings(const bus::mem::Settings& s) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->mem_settings = s;   // the bus thread writes it to the host block within a second
}

void DeviceHost::set_qemu_pid_provider(std::function<uint32_t()> f) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->qemu_pid = std::move(f);
}

void DeviceHost::set_bus_name_provider(std::function<std::string()> f) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->bus_name = std::move(f);
}

std::string DeviceHost::memory_json() const {
    std::string js, bus;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        js = impl_->mem_json;
        bus = bus::connect::state_json(impl_->bus_state);
    }
    if (js.empty()) return "{\"bus_open\":false,\"reported\":false,\"bus\":" + bus + "}";
    return "{\"bus_open\":true,\"bus\":" + bus + "," + js.substr(1);
}

std::string DeviceHost::endpoints_json() {
    using runtime::mj::quote;
    auto list = [](bool capture) {
        std::string o = "[";
        bool first = true;
        for (const auto& e : audio::list_endpoints(capture)) {
            o += std::string(first ? "" : ",") + "{\"name\":" + quote(e.name) + ",\"default\":" + (e.is_default ? "true" : "false") + "}";
            first = false;
        }
        return o + "]";
    };
    std::string cams = "[";
    bool first = true;
    for (const auto& c : camera::list_cameras()) {
        cams += std::string(first ? "" : ",") + "{\"name\":" + quote(c.name) + "}";
        first = false;
    }
    return "{\"ok\":true,\"outputs\":" + list(false) + ",\"inputs\":" + list(true) + ",\"cameras\":" + cams +
           "],\"mic_denied\":" + (audio::microphone_consent_denied() ? "true" : "false") +
           ",\"camera_denied\":" + (camera::camera_consent_denied() ? "true" : "false") + "}";
}

} // namespace wsm::devices
