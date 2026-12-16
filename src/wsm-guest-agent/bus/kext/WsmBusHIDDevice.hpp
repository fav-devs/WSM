// WsmBusHIDDevice: one virtual HID device per WSM bus HID channel (docs/virtual-devices.md, "Input devices").
// A plain IOHIDDevice published by the kext: macOS sees a native keyboard / mouse / gamepad (IOHIDFamily builds the
// event service, Game Controller framework picks up gamepads) without the restricted IOHIDUserDevice entitlement.
#pragma once
#include <IOKit/hid/IOHIDDevice.h>
#include "WsmBusPCI.hpp"

class WsmBusHIDDevice : public IOHIDDevice {
    OSDeclareDefaultStructors(WsmBusHIDDevice)

public:
    bool initWith(WsmBusPCI *bus, uint32_t chan, const struct wsmbus_hid_desc *hd, const uint8_t *report_desc,
                  const char *name);
    void detachFromBus() { fBus = nullptr; }
    void deliverInput(const uint8_t *report, uint32_t len, uint64_t when_ns);

    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    OSNumber *newVersionNumber() const override;
    OSNumber *newPrimaryUsagePageNumber() const override;
    OSNumber *newPrimaryUsageNumber() const override;
    OSNumber *newLocationIDNumber() const override;
    OSNumber *newCountryCodeNumber() const override;
    OSString *newTransportString() const override;
    OSString *newManufacturerString() const override;
    OSString *newProductString() const override;
    OSString *newSerialNumberString() const override;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
    void free() override;

private:
    WsmBusPCI *volatile fBus = nullptr;
    uint32_t fChan = 0;
    struct wsmbus_hid_desc fHd = {};
    uint8_t *fRd = nullptr;
    char fName[64] = {};
};
