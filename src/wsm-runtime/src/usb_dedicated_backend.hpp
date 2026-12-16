#pragma once
// usb_dedicated_backend.hpp - the Windows side of wsm/devices/usb/dedicated.hpp, used by wsmd: every USB device
// (libusb from QEMU's runtime, same backend selection as usb_passthrough.hpp so QEMU finds the same device), the
// PC's keyboard/mouse counts (Raw Input, every bus), and QMP device_add/device_del of usb-host.
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "wsm/devices/usb/dedicated.hpp"
#include "wsm/qmp_unix.hpp"

namespace wsm::runtime {

class WinUsbBackend : public devices::usb::UsbBackend {
public:
    // `qmp_socket` and `running` come from wsmd's runtime; `root_on_usb`: WSM's own files are on a USB drive.
    WinUsbBackend(std::string wsm_root, std::function<std::string()> qmp_socket, std::function<bool()> running,
                  std::function<bool()> root_on_usb)
        : root_(std::move(wsm_root)), qmp_(std::move(qmp_socket)), running_(std::move(running)), root_on_usb_(std::move(root_on_usb)) {}

    std::vector<devices::usb::UsbDev> enumerate() override {
        std::vector<devices::usb::UsbDev> out;
        const std::string dll = root_ + "\\runtime\\reims-ctl\\qemu\\current\\bin\\libusb-1.0.dll";
        HMODULE lib = LoadLibraryExA(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        capture_ = false;
        if (!lib) return out;
        // libusb 1.0 public ABI (structures are stable since 1.0.0).
        struct DevDesc { uint8_t len, type; uint16_t usb; uint8_t cls, sub, proto, packet; uint16_t vendor, product, release;
                         uint8_t manufacturer, product_str, serial, configs; };
        struct IfDesc { uint8_t bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints, cls, sub, proto, iInterface;
                        const void* endpoint; const unsigned char* extra; int extra_length; };
        struct Iface { const IfDesc* altsetting; int num_altsetting; };
        struct CfgDesc { uint8_t bLength, bDescriptorType; uint16_t wTotalLength; uint8_t bNumInterfaces, bConfigurationValue, iConfiguration,
                         bmAttributes, MaxPower; const Iface* interface_; const unsigned char* extra; int extra_length; };
        using Init = int (*)(void**);
        using Exit = void (*)(void*);
        using List = intptr_t (*)(void*, void***);
        using Free = void (*)(void**, int);
        using Desc = int (*)(void*, DevDesc*);
        using Number = uint8_t (*)(void*);
        using Ports = int (*)(void*, uint8_t*, int);
        using Cfg = int (*)(void*, uint8_t, CfgDesc**);
        using FreeCfg = void (*)(CfgDesc*);
        using SetOption = int (*)(void*, int, ...);
        auto sym = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(lib, n)); };
        auto init = reinterpret_cast<Init>(sym("libusb_init"));
        auto exit = reinterpret_cast<Exit>(sym("libusb_exit"));
        auto list = reinterpret_cast<List>(sym("libusb_get_device_list"));
        auto free_list = reinterpret_cast<Free>(sym("libusb_free_device_list"));
        auto desc = reinterpret_cast<Desc>(sym("libusb_get_device_descriptor"));
        auto bus = reinterpret_cast<Number>(sym("libusb_get_bus_number"));
        auto address = reinterpret_cast<Number>(sym("libusb_get_device_address"));
        auto ports = reinterpret_cast<Ports>(sym("libusb_get_port_numbers"));
        auto cfg = reinterpret_cast<Cfg>(sym("libusb_get_config_descriptor"));
        auto free_cfg = reinterpret_cast<FreeCfg>(sym("libusb_free_config_descriptor"));
        auto set_option = reinterpret_cast<SetOption>(sym("libusb_set_option"));
        void* ctx = nullptr;
        void** devs = nullptr;
        if (init && exit && list && free_list && desc && bus && address && init(&ctx) == 0) {
            // UsbDk: QEMU can take a device from its Windows driver and give it back on release (no driver swap).
            capture_ = set_option && set_option(ctx, 1 /*LIBUSB_OPTION_USE_USBDK*/) == 0;
            intptr_t n = list(ctx, &devs);
            for (intptr_t i = 0; i < n; i++) {
                DevDesc d{};
                if (desc(devs[i], &d) != 0) continue;
                devices::usb::UsbDev u;
                u.vid = d.vendor, u.pid = d.product, u.dev_class = d.cls;
                u.bus = bus(devs[i]), u.address = address(devs[i]);
                uint8_t p[8];
                int np = ports ? ports(devs[i], p, 8) : 0;
                if (np > 0) {
                    u.port = std::to_string(u.bus) + "-";
                    for (int k = 0; k < np; k++) u.port += (k ? "." : "") + std::to_string(p[k]);
                }
                CfgDesc* c = nullptr;
                if (cfg && free_cfg && cfg(devs[i], 0, &c) == 0 && c) {
                    for (int k = 0; k < c->bNumInterfaces; k++)
                        if (c->interface_[k].num_altsetting > 0) {
                            const IfDesc& a = c->interface_[k].altsetting[0];
                            u.ifaces.push_back({a.cls, a.sub, a.proto});
                        }
                    free_cfg(c);
                }
                const uint32_t r = devices::usb::roles(u);
                if (r & devices::usb::RoleHub) continue;   // root hubs and hubs: never offered (the rails would refuse anyway)
                // Product strings need the device opened (it may not be ours to open): describe it by what it is.
                auto rn = devices::usb::role_names(r);
                u.name = rn.empty() ? std::string("USB device") : rn[0] == "apple" && rn.size() > 1 ? "Apple " + rn[1] : rn[0];
                u.name[0] = static_cast<char>(toupper(static_cast<unsigned char>(u.name[0])));
                // A USB sound device may be Windows' default one; asking costs a click, losing sound silently costs more.
                u.default_audio = (r & devices::usb::RoleAudio) != 0;
                u.holds_wsm_storage = (r & devices::usb::RoleStorage) && root_on_usb_ && root_on_usb_();
                out.push_back(std::move(u));
            }
            if (devs) free_list(devs, 1);
            exit(ctx);
        }
        FreeLibrary(lib);
        return out;
    }

    devices::usb::HostFacts facts() override {
        devices::usb::HostFacts f;
        UINT n = 0;
        GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
        std::vector<RAWINPUTDEVICELIST> l(n);
        if (n && GetRawInputDeviceList(l.data(), &n, sizeof(RAWINPUTDEVICELIST)) != static_cast<UINT>(-1))
            for (UINT i = 0; i < n; i++) {
                if (l[i].dwType == RIM_TYPEKEYBOARD) f.keyboards++;
                if (l[i].dwType == RIM_TYPEMOUSE) f.mice++;
            }
        // Windows lists a few virtual keyboards (Remote Desktop, some laptops' hotkey devices): counted too, so the
        // "only keyboard" rail can miss on such PCs. It errs on the side of not asking; the doc says so.
        f.capture_available = capture_;
        return f;
    }

    bool vm_running() override { return running_ && running_(); }

    bool attach(const devices::usb::UsbDev& d, std::string& err) override {
        const std::string id = qid(d);
        std::string r;
        core::QmpUnixClient q(qmp_());
        bool ok = q.execute("{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\"" + id +
                                "\",\"hostbus\":" + std::to_string(d.bus) + ",\"hostaddr\":" + std::to_string(d.address) + "}}",
                            r, 10000) &&
                  r.find("\"return\"") != std::string::npos;
        if (!ok) err = r.empty() ? "QEMU did not answer." : r;
        return ok;
    }

    bool detach(const devices::usb::UsbDev& d, std::string& err) override {
        std::string r;
        core::QmpUnixClient q(qmp_());
        bool ok = q.execute("{\"execute\":\"device_del\",\"arguments\":{\"id\":\"" + qid(d) + "\"}}", r, 10000) &&
                  r.find("\"return\"") != std::string::npos;
        if (!ok) err = r.empty() ? "QEMU did not answer." : r;
        return ok;
    }

private:
    // One QEMU id per device key (QEMU ids: letters, digits, '-', '_', '.').
    static std::string qid(const devices::usb::UsbDev& d) {
        std::string k = devices::usb::device_key(d), out = "wsmded_";
        for (char c : k) out += (isalnum(static_cast<unsigned char>(c)) || c == '.') ? c : '_';
        return out;
    }

    std::string root_;
    std::function<std::string()> qmp_;
    std::function<bool()> running_, root_on_usb_;
    bool capture_ = false;
};

} // namespace wsm::runtime
