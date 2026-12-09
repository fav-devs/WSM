#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace wsm::runtime {
// Apple devices (iPhone, iPad) and USB Bluetooth adapters (device class 0xE0). An adapter given
// to macOS is unavailable to Windows meanwhile; macOS drives only Apple-compatible (Broadcom)
// Bluetooth chips by itself.
struct UsbAppleDevice { unsigned bus, address, product, vendor = 0x05ac; bool bluetooth = false; bool camera = false; };

// Enumerate Apple's devices using the same libusb shipped with QEMU. Listing does not open or
// rebind a device. Attaching still requires a suitable Windows driver and an explicit user action.
// `include_cameras` also lists USB video devices (UVC webcams: class 0x0E, or the 0xEF/2/1 "interface association"
// composite most webcams use). Experimental, see docs/camera-mic.md; off unless asked.
inline bool enumerate_apple_usb(const std::string& root, std::vector<UsbAppleDevice>& result, bool include_cameras = false) {
    const std::string dll = root + "\\runtime\\reims-ctl\\qemu\\current\\bin\\libusb-1.0.dll";
    HMODULE lib = LoadLibraryA(dll.c_str());
    if (!lib) return false;
    struct Descriptor { uint8_t len, type; uint16_t usb; uint8_t cls, sub, protocol, packet;
        uint16_t vendor, product, release; uint8_t manufacturer, name, serial, configs; };
    static_assert(sizeof(Descriptor) == 18, "libusb descriptor layout");
    using Init = int (*)(void**); using Exit = void (*)(void*);
    using List = intptr_t (*)(void*, void***); using Free = void (*)(void**, int);
    using Desc = int (*)(void*, Descriptor*); using Number = uint8_t (*)(void*);
    auto init = reinterpret_cast<Init>(GetProcAddress(lib, "libusb_init"));
    auto exit = reinterpret_cast<Exit>(GetProcAddress(lib, "libusb_exit"));
    auto list = reinterpret_cast<List>(GetProcAddress(lib, "libusb_get_device_list"));
    auto free_list = reinterpret_cast<Free>(GetProcAddress(lib, "libusb_free_device_list"));
    auto desc = reinterpret_cast<Desc>(GetProcAddress(lib, "libusb_get_device_descriptor"));
    auto bus = reinterpret_cast<Number>(GetProcAddress(lib, "libusb_get_bus_number"));
    auto address = reinterpret_cast<Number>(GetProcAddress(lib, "libusb_get_device_address"));
    // QEMU's usb-host turns on libusb's UsbDk backend on Windows (LIBUSB_OPTION_USE_USBDK = 1)
    // when UsbDk is installed. UsbDk numbers buses and addresses differently from the default
    // WinUSB backend (a Bluetooth adapter: bus 1 addr 7 here, bus 2 addr 15 for QEMU), so the
    // list must use the same backend or device_add looks for the wrong device: iPhones never
    // connected. UsbDk also opens devices that Apple's own Windows driver holds.
    using SetOption = int (*)(void*, int, ...);
    auto set_option = reinterpret_cast<SetOption>(GetProcAddress(lib, "libusb_set_option"));
    bool ok = init && exit && list && free_list && desc && bus && address;
    void* context = nullptr; void** devices = nullptr;
    if (ok) ok = init(&context) == 0;
    if (ok && set_option) set_option(context, 1 /*LIBUSB_OPTION_USE_USBDK*/);   // fails harmlessly without UsbDk
    if (ok) {
        intptr_t count = list(context, &devices); ok = count >= 0;
        for (intptr_t i = 0; i < count; ++i) {
            Descriptor d{};
            if (desc(devices[i], &d) != 0 || d.cls == 9) continue;          // never hubs
            const bool apple = d.vendor == 0x05ac;
            const bool bluetooth = d.cls == 0xE0 && d.sub == 0x01 && d.protocol == 0x01;
            const bool video = d.cls == 0x0E || (d.cls == 0xEF && d.sub == 0x02 && d.protocol == 0x01);
            if (apple || bluetooth || (include_cameras && video))
                result.push_back({bus(devices[i]), address(devices[i]), d.product, d.vendor, bluetooth && !apple, video && !apple && !bluetooth});
        }
        if (devices) free_list(devices, 1);
        exit(context);
    }
    FreeLibrary(lib);
    return ok;
}
}
