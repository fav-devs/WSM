#pragma once
// The real transport: the named section and events that QEMU's wsm-bus-pci creates (packaging/qemu/wsm-bus/wsm-bus-pci.c).
//   Local\WSM.Bus.<name>.shm       section (BAR1)
//   Local\WSM.Bus.<name>.doorbell  auto-reset event, set by QEMU when the guest writes DOORBELL
//   Local\WSM.Bus.<name>.irq       auto-reset event, set by us; QEMU raises the guest interrupt
// QEMU creates them at VM start; wsmd opens them (open() fails with ERROR_FILE_NOT_FOUND until the VM runs with the
// device, which is the normal "bus not available" case). Windows only.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

#include "transport.hpp"

namespace wsm::bus {

class WinBusTransport : public Transport {
public:
    WinBusTransport() = default;
    WinBusTransport(const WinBusTransport&) = delete;
    WinBusTransport& operator=(const WinBusTransport&) = delete;
    ~WinBusTransport() override { close(); }

    // name: the device's name= property (WSM uses the VM id). Returns 0 or the Win32 error.
    unsigned long open(const std::wstring& name) { return open_base(L"Local\\WSM.Bus." + name + L"."); }
    // base: the objects' common prefix, e.g. Local\WSM.Bus.<name>. or Session\<n>\WSM.Bus.<name>. (bus_connect.hpp).
    unsigned long open_base(const std::wstring& base) {
        close();
        section_ = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, (base + L"shm").c_str());
        if (!section_) return fail();
        view_ = static_cast<uint8_t*>(MapViewOfFile(section_, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        if (!view_) return fail();
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(view_, &mbi, sizeof(mbi))) return fail();
        size_ = mbi.RegionSize;   // the section size rounded to pages: QEMU uses whole MiB, so exact
        doorbell_ = OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, (base + L"doorbell").c_str());
        if (!doorbell_) return fail();
        irq_ = OpenEventW(EVENT_MODIFY_STATE, FALSE, (base + L"irq").c_str());
        if (!irq_) return fail();
        return 0;
    }
    void close() {
        if (view_) UnmapViewOfFile(view_);
        for (HANDLE* h : {&section_, &doorbell_, &irq_})
            if (*h) { CloseHandle(*h); *h = nullptr; }
        view_ = nullptr;
        size_ = 0;
    }
    bool is_open() const { return view_ != nullptr; }

    uint8_t* shm() override { return view_; }
    uint64_t size() const override { return size_; }
    void interrupt_guest() override { if (irq_) SetEvent(irq_); }
    bool wait_doorbell(uint32_t timeout_ms) override {
        return doorbell_ && WaitForSingleObject(doorbell_, timeout_ms) == WAIT_OBJECT_0;
    }
    HANDLE doorbell_event() const { return doorbell_; }   // for WaitForMultipleObjects with a stop event

private:
    unsigned long fail() {
        unsigned long e = GetLastError();
        close();
        return e ? e : ERROR_GEN_FAILURE;
    }
    HANDLE section_ = nullptr, doorbell_ = nullptr, irq_ = nullptr;
    uint8_t* view_ = nullptr;
    uint64_t size_ = 0;
};

} // namespace wsm::bus
#endif
