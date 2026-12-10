// WsmBusHIDDevice.cpp - see WsmBusHIDDevice.hpp.
#include "WsmBusHIDDevice.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>

#define super IOHIDDevice
OSDefineMetaClassAndStructors(WsmBusHIDDevice, IOHIDDevice)

bool WsmBusHIDDevice::initWith(WsmBusPCI *bus, uint32_t chan, const struct wsmbus_hid_desc *hd, const uint8_t *rd,
                               const char *name)
{
    if (!super::init(nullptr)) return false;
    fBus = bus;
    fChan = chan;
    fHd = *hd;
    fRd = (uint8_t *)IOMalloc(hd->report_desc_len);
    if (!fRd) return false;
    memcpy(fRd, rd, hd->report_desc_len);
    strlcpy(fName, name, sizeof(fName));
    return true;
}

void WsmBusHIDDevice::free()
{
    if (fRd) {
        IOFree(fRd, fHd.report_desc_len);
        fRd = nullptr;
    }
    super::free();
}

void WsmBusHIDDevice::deliverInput(const uint8_t *report, uint32_t len, uint64_t when_ns)
{
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(report, len, kIODirectionNone);
    AbsoluteTime t;
    if (!md) return;
    nanoseconds_to_absolutetime(when_ns, &t);
    handleReportWithTime(t, md, kIOHIDReportTypeInput, 0);
    md->release();
}

IOReturn WsmBusHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(fRd, fHd.report_desc_len, kIODirectionNone);
    if (!md) return kIOReturnNoMemory;
    *descriptor = md;
    return kIOReturnSuccess;
}

OSNumber *WsmBusHIDDevice::newVendorIDNumber() const { return OSNumber::withNumber(fHd.vendor_id, 32); }
OSNumber *WsmBusHIDDevice::newProductIDNumber() const { return OSNumber::withNumber(fHd.product_id, 32); }
OSNumber *WsmBusHIDDevice::newVersionNumber() const { return OSNumber::withNumber(fHd.version_number, 32); }
OSNumber *WsmBusHIDDevice::newPrimaryUsagePageNumber() const { return OSNumber::withNumber(fHd.primary_usage_page, 32); }
OSNumber *WsmBusHIDDevice::newPrimaryUsageNumber() const { return OSNumber::withNumber(fHd.primary_usage, 32); }
OSNumber *WsmBusHIDDevice::newLocationIDNumber() const { return OSNumber::withNumber(0x57420000u | fChan, 32); }
OSNumber *WsmBusHIDDevice::newCountryCodeNumber() const { return OSNumber::withNumber(fHd.country_code, 32); }
OSString *WsmBusHIDDevice::newTransportString() const { return OSString::withCString("Virtual"); }
OSString *WsmBusHIDDevice::newManufacturerString() const { return OSString::withCString("WSM (Windows)"); }
OSString *WsmBusHIDDevice::newProductString() const { return OSString::withCString(fName[0] ? fName : "WSM HID"); }
OSString *WsmBusHIDDevice::newSerialNumberString() const
{
    char s[24];
    snprintf(s, sizeof(s), "WSM-%u-%u", fChan, fHd.product_id);
    return OSString::withCString(s);
}

// Output reports from macOS (keyboard LEDs, gamepad rumble) go back to Windows; the host decides what to do with them.
IOReturn WsmBusHIDDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits)
{
    uint8_t buf[WSMBUS_HID_REPORT_MAX];
    WsmBusPCI *bus = fBus;
    if (reportType != kIOHIDReportTypeOutput) return kIOReturnUnsupported;
    if (!bus) return kIOReturnNotAttached;
    IOByteCount n = report->getLength();
    if (n > sizeof(buf)) n = sizeof(buf);
    report->readBytes(0, buf, n);
    return bus->hidOutput(fChan, buf, (uint32_t)n);
}

IOReturn WsmBusHIDDevice::getReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits)
{
    return kIOReturnUnsupported;   // feature reports are not bridged (none of the synthesized descriptors declares one)
}
