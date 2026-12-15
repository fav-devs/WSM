#pragma once
// dedicated.hpp - "give this USB device to the Mac" (docs/virtual-devices.md, "USB and Bluetooth"). A whole physical
// USB device moves to macOS through QEMU's usb-host and comes back to Windows later. Unlike the shared virtual devices
// (audio, camera, input over the WSM bus), only one system can own it at a time, so this is for a spare device: a USB
// Bluetooth dongle for the Mac, an iPhone, a MIDI keyboard, a dongle-licensed tool.
//
// Pure C++20 (tested on Linux, tests/bus/wsm_usb_dedicated_tests.cpp); the Windows parts are behind UsbBackend
// (usb_backend_win.cpp: libusb enumeration, QMP device_add/device_del). Per device:
//
//     Windows --give--> Detaching --ok--> Mac --return / macOS stops--> Returning --ok--> Windows
//                           \--fail--> Windows (error kept)         \--fail--> Mac (error kept; retry or stop macOS)
//
// Guard rails refuse or ask before giving away what Windows cannot do without (its only keyboard or mouse, the
// default audio device, the disk WSM runs from, a hub). Choices are remembered per device: "mac" gives it
// automatically whenever macOS runs (and the device is plugged in), "windows" hides the offer, "ask" is the default.
// When macOS stops, everything is Windows' again: QEMU's exit releases the devices.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../../mini_json.hpp"

namespace wsm::devices::usb {

struct UsbIface {
    uint8_t cls = 0, sub = 0, proto = 0;
};

struct UsbDev {
    uint16_t vid = 0, pid = 0;
    uint8_t bus = 0, address = 0;   // change on every re-plug
    std::string port;               // physical port path ("1-4.2"): stable while it stays in the same socket
    std::string serial;             // iSerialNumber when readable (stable across ports)
    std::string name;               // product string or a description from the class
    uint8_t dev_class = 0;
    std::vector<UsbIface> ifaces;
    bool holds_wsm_storage = false; // a disk WSM's files (VM disks, runtime) live on
    bool default_audio = false;     // Windows' default playback or recording device
};

// Facts about the PC the guard rails need (backend: Raw Input device counts, all buses, not only USB).
struct HostFacts {
    int keyboards = 0, mice = 0;    // every keyboard/mouse Windows sees (laptop keyboard and touchpad included)
    bool capture_available = true;  // UsbDk installed (or the device has WinUSB): QEMU can take a device at all
};

enum Role : uint32_t {
    RoleKeyboard = 1, RoleMouse = 2, RoleAudio = 4, RoleVideo = 8, RoleBluetooth = 16, RoleStorage = 32, RoleHub = 64,
    RoleApple = 128, RoleNetwork = 256,
};

inline uint32_t roles(const UsbDev& d) {
    uint32_t r = 0;
    if (d.vid == 0x05AC) r |= RoleApple;
    auto add = [&](uint8_t c, uint8_t s, uint8_t p) {
        if (c == 0x03 && s == 0x01 && p == 0x01) r |= RoleKeyboard;
        if (c == 0x03 && s == 0x01 && p == 0x02) r |= RoleMouse;
        if (c == 0x01) r |= RoleAudio;
        if (c == 0x0E) r |= RoleVideo;
        if (c == 0xE0 && s == 0x01 && p == 0x01) r |= RoleBluetooth;
        if (c == 0x08) r |= RoleStorage;
        if (c == 0x09) r |= RoleHub;
        if (c == 0x02 && (s == 0x06 || s == 0x0D)) r |= RoleNetwork;   // CDC ECM / NCM
    };
    add(d.dev_class, 0, 0);
    if (d.dev_class == 0xE0) add(0xE0, 0x01, 0x01);
    for (const auto& i : d.ifaces) add(i.cls, i.sub, i.proto);
    return r;
}

inline std::vector<std::string> role_names(uint32_t r) {
    static const std::pair<uint32_t, const char*> names[] = {
        {RoleKeyboard, "keyboard"}, {RoleMouse, "mouse"}, {RoleAudio, "audio"}, {RoleVideo, "camera"},
        {RoleBluetooth, "bluetooth"}, {RoleStorage, "storage"}, {RoleHub, "hub"}, {RoleApple, "apple"}, {RoleNetwork, "network"}};
    std::vector<std::string> out;
    for (const auto& [bit, n] : names)
        if (r & bit) out.emplace_back(n);
    return out;
}

// Stable identity: serial number if the device has one, else the port it is in.
inline std::string device_key(const UsbDev& d) {
    char b[16];
    std::snprintf(b, sizeof(b), "%04x:%04x", d.vid, d.pid);
    std::string k = b;
    if (!d.serial.empty()) return k + "/" + d.serial;
    if (!d.port.empty()) return k + "@" + d.port;
    return k;
}

// ===== guard rails =====
enum class Level { Info, Confirm, Refuse };   // Confirm: only with force (an explicit "give it anyway"); never automatic
struct Warning {
    std::string code;
    Level level = Level::Info;
    std::string text;
};

inline std::vector<Warning> guard_rails(const UsbDev& d, const HostFacts& f) {
    std::vector<Warning> w;
    const uint32_t r = roles(d);
    if (!f.capture_available)
        w.push_back({"no-capture", Level::Refuse,
                     "USB pass-through needs UsbDk (or a WinUSB driver for this device). Install it from the Devices page first."});
    if (r & RoleHub) w.push_back({"hub", Level::Refuse, "Hubs cannot be given to macOS; give the device plugged into it instead."});
    if (d.holds_wsm_storage)
        w.push_back({"wsm-storage", Level::Refuse, "WSM itself runs from this drive: Windows and macOS would both lose it."});
    if ((r & RoleKeyboard) && f.keyboards <= 1)
        w.push_back({"only-keyboard", Level::Confirm,
                     "This is the PC's only keyboard. Windows will have no keyboard until macOS gives it back or stops."});
    if ((r & RoleMouse) && f.mice <= 1)
        w.push_back({"only-mouse", Level::Confirm,
                     "This is the PC's only mouse. Windows will have no pointer until macOS gives it back or stops."});
    if (d.default_audio)
        w.push_back({"default-audio", Level::Confirm,
                     "Windows uses this as its default sound device. WSM Audio already plays the Mac's sound on it without giving it away."});
    if ((r & RoleStorage) && !d.holds_wsm_storage)
        w.push_back({"storage", Level::Confirm, "Windows will lose this drive while macOS has it. Close files open on it first."});
    if (r & RoleVideo)
        w.push_back({"camera", Level::Info, "The WSM Camera shares this webcam with Windows; giving it away makes it Mac-only."});
    if ((r & RoleBluetooth) && d.vid != 0x0A5C && d.vid != 0x05AC)
        w.push_back({"bt-driver", Level::Info,
                     "macOS only drives Broadcom (Apple-compatible) Bluetooth chips; this adapter will probably show as unsupported."});
    if ((r & (RoleKeyboard | RoleMouse)) && !(r & ~(RoleKeyboard | RoleMouse | RoleApple)))
        w.push_back({"input-shared", Level::Info, "Keyboards and mice can also be shared with the Mac without giving them away (Devices > Input)."});
    return w;
}

inline Level worst(const std::vector<Warning>& w) {
    Level l = Level::Info;
    for (const auto& x : w) l = std::max(l, x.level);
    return l;
}

// ===== state =====
enum class Owner { Windows, Detaching, Mac, Returning };
enum class Choice { Ask, Mac, Windows };

inline const char* owner_name(Owner o) {
    return o == Owner::Windows ? "windows" : o == Owner::Detaching ? "detaching" : o == Owner::Mac ? "mac" : "returning";
}
inline const char* choice_name(Choice c) { return c == Choice::Ask ? "ask" : c == Choice::Mac ? "mac" : "windows"; }
inline bool parse_choice(const std::string& s, Choice& c) {
    if (s == "ask") c = Choice::Ask;
    else if (s == "mac") c = Choice::Mac;
    else if (s == "windows") c = Choice::Windows;
    else return false;
    return true;
}

// Remembered choices, saved as a JSON object {"<device key>":"mac"|"windows"} ("ask" is the absence of an entry).
inline std::string save_choices(const std::map<std::string, Choice>& m) {
    std::string out = "{";
    bool first = true;
    for (const auto& [k, c] : m) {
        if (c == Choice::Ask) continue;
        out += (first ? "" : ",") + runtime::mj::quote(k) + ":" + runtime::mj::quote(choice_name(c));
        first = false;
    }
    return out + "}";
}
inline std::map<std::string, Choice> load_choices(const std::string& text) {
    std::map<std::string, Choice> m;
    runtime::mj::Value v;
    if (!runtime::mj::parse(text, v) || !v.is_obj()) return m;
    for (const auto& [k, val] : v.o) {
        Choice c;
        if (val.is_str() && parse_choice(val.s, c) && c != Choice::Ask && k.size() <= 160) m[k] = c;
    }
    return m;
}

class UsbBackend {
public:
    virtual ~UsbBackend() = default;
    virtual std::vector<UsbDev> enumerate() = 0;
    virtual HostFacts facts() = 0;
    virtual bool vm_running() = 0;
    // QMP device_add usb-host / device_del. Blocking (QEMU answers within seconds); `err` for the Manager.
    virtual bool attach(const UsbDev& d, std::string& err) = 0;
    virtual bool detach(const UsbDev& d, std::string& err) = 0;
};

struct DeviceView {
    UsbDev dev;
    std::string key;
    Owner owner = Owner::Windows;
    Choice choice = Choice::Ask;
    std::vector<Warning> warnings;
    std::string error;   // last failure, cleared by the next success
    bool automatic = false;   // given by a remembered choice, not a click
};

class DedicatedUsb {
public:
    using SaveFn = std::function<void(const std::string& json)>;

    DedicatedUsb(UsbBackend& b, std::map<std::string, Choice> choices = {}, SaveFn save = {})
        : b_(b), choices_(std::move(choices)), save_(std::move(save)) {}

    // Re-enumerate. New devices with a "mac" choice are given automatically while macOS runs; unplugged ones are
    // forgotten (their QEMU device is removed if the Mac had them).
    void refresh() {
        auto list = b_.enumerate();
        auto facts = b_.facts();
        std::vector<std::string> to_give, gone_mac;
        std::vector<UsbDev> gone_devs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            facts_ = facts;
            std::map<std::string, DeviceView> next;
            for (auto& d : list) {
                std::string k = device_key(d);
                if (next.count(k)) continue;   // two identical serial-less devices on one port cannot happen; be safe
                auto it = devs_.find(k);
                DeviceView v = it != devs_.end() ? it->second : DeviceView{};
                v.dev = d;
                v.key = k;
                v.choice = choice_of(k);
                v.warnings = guard_rails(d, facts);
                if (it == devs_.end() && v.choice == Choice::Mac && running_) to_give.push_back(k);
                next[k] = std::move(v);
            }
            for (auto& [k, v] : devs_)
                if (!next.count(k) && (v.owner == Owner::Mac || v.owner == Owner::Detaching)) gone_devs.push_back(v.dev);
            devs_ = std::move(next);
        }
        for (auto& d : gone_devs) {
            std::string err;
            b_.detach(d, err);   // the QEMU object of a vanished device; failure is harmless
        }
        for (auto& k : to_give) give(k, false, true);
    }

    // Explicit "give to the Mac". force accepts Confirm-level warnings. Returns 0, or an HTTP-ish status: 404 unknown
    // device, 409 not Windows-owned / macOS not running, 412 needs confirmation, 403 refused, 502 QEMU failed.
    int give(const std::string& key, bool force, bool automatic = false) {
        UsbDev d;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = devs_.find(key);
            if (it == devs_.end()) return 404;
            DeviceView& v = it->second;
            if (!running_) return set_err(v, 409, "Start macOS first.");
            if (v.owner != Owner::Windows) return set_err(v, 409, "The device is not Windows' right now.");
            Level l = worst(v.warnings);
            if (l == Level::Refuse) return set_err(v, 403, first_text(v.warnings, Level::Refuse));
            if (l == Level::Confirm && (!force || automatic)) return set_err(v, 412, first_text(v.warnings, Level::Confirm));
            v.owner = Owner::Detaching;
            v.automatic = automatic;
            d = v.dev;
        }
        std::string err;
        bool ok = b_.attach(d, err);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devs_.find(key);
        if (it == devs_.end()) return 404;   // unplugged meanwhile
        DeviceView& v = it->second;
        if (!running_) {   // macOS stopped during the attach: QEMU's exit already returned it
            v.owner = Owner::Windows;
            return 409;
        }
        v.owner = ok ? Owner::Mac : Owner::Windows;
        v.error = ok ? "" : (err.empty() ? "QEMU could not take the device (driver, or in use by a Windows program)." : err);
        return ok ? 0 : 502;
    }

    // Back to Windows. Returns 0, 404, 409 (not Mac-owned), 502 (QEMU refused: stays Mac's, error kept).
    int give_back(const std::string& key) {
        UsbDev d;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = devs_.find(key);
            if (it == devs_.end()) return 404;
            if (it->second.owner != Owner::Mac) return set_err(it->second, 409, "The Mac does not have this device.");
            it->second.owner = Owner::Returning;
            d = it->second.dev;
        }
        std::string err;
        bool ok = b_.detach(d, err);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devs_.find(key);
        if (it == devs_.end()) return 0;
        DeviceView& v = it->second;
        if (v.owner != Owner::Returning) return 0;   // macOS stopped meanwhile: already Windows'
        v.owner = ok ? Owner::Windows : Owner::Mac;
        v.error = ok ? "" : (err.empty() ? "macOS did not release the device; stop macOS to get it back." : err);
        v.automatic = false;
        return ok ? 0 : 502;
    }

    void set_choice(const std::string& key, Choice c) {
        std::string json;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (c == Choice::Ask) choices_.erase(key);
            else choices_[key] = c;
            auto it = devs_.find(key);
            if (it != devs_.end()) it->second.choice = c;
            json = save_choices(choices_);
        }
        if (save_) save_(json);
    }

    // macOS started: give the remembered devices. macOS stopped: QEMU released everything.
    void vm_state(bool running) {
        std::vector<std::string> to_give;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (running == running_) return;
            running_ = running;
            for (auto& [k, v] : devs_) {
                if (!running && v.owner != Owner::Windows) {
                    v.owner = Owner::Windows;
                    v.automatic = false;
                    v.error.clear();
                }
                if (running && v.choice == Choice::Mac && v.owner == Owner::Windows) to_give.push_back(k);
            }
        }
        for (auto& k : to_give) give(k, false, true);
    }

    std::map<std::string, Choice> choices() const {
        std::lock_guard<std::mutex> lk(mu_);
        return choices_;
    }
    // Replace every remembered choice (the Wsmfile's devices.usb.remember / the settings API).
    void set_choices(const std::map<std::string, Choice>& want) {
        for (const auto& [k, c] : choices())
            if (!want.count(k)) set_choice(k, Choice::Ask);
        for (const auto& [k, c] : want) set_choice(k, c);
    }

    std::vector<DeviceView> devices() const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<DeviceView> out;
        for (const auto& [k, v] : devs_) out.push_back(v);
        return out;
    }

    // ----- HTTP API (wsmd routes /api/devices/usb*) -----
    //   GET  /api/devices/usb                -> {"ok":true,"vm_running":b,"devices":[...]}
    //   POST /api/devices/usb/give   {"key":"...","force":false}
    //   POST /api/devices/usb/return {"key":"..."}
    //   POST /api/devices/usb/choice {"key":"...","choice":"ask"|"mac"|"windows"}
    std::pair<int, std::string> handle(const std::string& method, const std::string& path, const std::string& body) {
        using runtime::mj::quote;
        if (method == "GET" && path == "/api/devices/usb") {
            refresh();
            std::string o = std::string("{\"ok\":true,\"vm_running\":") + (running_.load() ? "true" : "false") + ",\"devices\":[";
            bool first = true;
            for (const auto& v : devices()) {
                char id[12];
                std::snprintf(id, sizeof(id), "%04x:%04x", v.dev.vid, v.dev.pid);
                o += first ? "" : ",";
                first = false;
                o += "{\"key\":" + quote(v.key) + ",\"id\":" + quote(id) + ",\"name\":" + quote(v.dev.name) + ",\"port\":" + quote(v.dev.port) +
                     ",\"owner\":" + quote(owner_name(v.owner)) + ",\"choice\":" + quote(choice_name(v.choice)) +
                     ",\"automatic\":" + (v.automatic ? "true" : "false") + ",\"error\":" + quote(v.error) + ",\"roles\":[";
                auto rn = role_names(roles(v.dev));
                for (size_t i = 0; i < rn.size(); i++) o += (i ? "," : "") + quote(rn[i]);
                o += "],\"warnings\":[";
                for (size_t i = 0; i < v.warnings.size(); i++) {
                    const auto& w = v.warnings[i];
                    o += std::string(i ? "," : "") + "{\"code\":" + quote(w.code) + ",\"level\":" +
                         quote(w.level == Level::Info ? "info" : w.level == Level::Confirm ? "confirm" : "refuse") + ",\"text\":" + quote(w.text) + "}";
                }
                o += "]}";
            }
            return {200, o + "]}"};
        }
        if (method != "POST") return {405, R"({"ok":false,"error":"method not allowed"})"};
        runtime::mj::Value v;
        if (!runtime::mj::parse(body, v) || !v.is_obj() || v.str("key").empty()) return {400, R"({"ok":false,"error":"expected {\"key\":...}"})"};
        const std::string key = v.str("key");
        int rc;
        if (path == "/api/devices/usb/give") rc = give(key, v.boolean("force", false));
        else if (path == "/api/devices/usb/return") rc = give_back(key);
        else if (path == "/api/devices/usb/choice") {
            Choice c;
            if (!parse_choice(v.str("choice"), c)) return {400, R"({"ok":false,"error":"choice must be ask, mac or windows"})"};
            set_choice(key, c);   // remembering a device that is not plugged in right now is fine
            rc = 0;
        } else {
            return {404, R"({"ok":false,"error":"not found"})"};
        }
        if (rc == 0) return {200, R"({"ok":true})"};
        std::string err = error_of(key);
        return {rc, "{\"ok\":false,\"needs_confirmation\":" + std::string(rc == 412 ? "true" : "false") +
                        ",\"error\":" + quote(err.empty() ? "No such device. Refresh the list." : err) + "}"};
    }

private:
    Choice choice_of(const std::string& k) const {
        auto it = choices_.find(k);
        return it == choices_.end() ? Choice::Ask : it->second;
    }
    static std::string first_text(const std::vector<Warning>& w, Level l) {
        for (const auto& x : w)
            if (x.level == l) return x.text;
        return {};
    }
    static int set_err(DeviceView& v, int code, const std::string& text) {
        v.error = text;
        return code;
    }
    std::string error_of(const std::string& k) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = devs_.find(k);
        return it == devs_.end() ? std::string() : it->second.error;
    }

    UsbBackend& b_;
    mutable std::mutex mu_;
    std::map<std::string, DeviceView> devs_;
    std::map<std::string, Choice> choices_;
    SaveFn save_;
    HostFacts facts_;
    std::atomic<bool> running_{false};
};

} // namespace wsm::devices::usb
