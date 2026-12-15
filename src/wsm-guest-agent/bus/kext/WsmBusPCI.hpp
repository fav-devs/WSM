// WsmBusPCI: IOKit driver for QEMU's wsm-bus-pci (PCI 1234:5748; docs/wsm-bus.md). Maps the registers and the shared
// window, runs the guest side of the bus control protocol (wsm_bus_core.c) on its work loop, publishes one IOHIDDevice
// per HID channel (WsmBusHIDDevice) and serves user processes through WsmBusUserClient (audio plug-in, camera extension).
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>
#include "WsmBusBalloon.hpp"

extern "C" {
#include "wsm_bus_proto.h"
#include "wsm_bus_devices.h"
#include "wsm_bus_core.h"
#include "wsm_bus_uc.h"
}

class WsmBusUserClient;
class WsmBusHIDDevice;

class WsmBusPCI : public IOService {
    OSDeclareDefaultStructors(WsmBusPCI)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;

    // ---- for WsmBusUserClient (every call takes the work-loop gate) ----
    IOReturn ucGetInfo(uint64_t out[6]);
    IOReturn ucGetDevice(WsmBusUserClient *c, uint32_t chan, struct wsmbus_uc_device *out);
    IOReturn ucGetDesc(uint32_t chan, void *out, uint32_t *len);
    IOReturn ucOpen(WsmBusUserClient *c, uint32_t chan, uint32_t gen, uint32_t cls, const void *params, uint32_t plen,
                    int32_t *status);
    IOReturn ucClose(WsmBusUserClient *c, uint32_t chan);
    IOReturn ucMap(WsmBusUserClient *c, uint32_t chan, task_t task, uint64_t out[4]);
    IOReturn ucNotify(WsmBusUserClient *c, uint32_t chan);
    IOReturn ucWait(WsmBusUserClient *c, uint64_t mask, uint32_t timeout_ms, uint64_t *got);
    IOReturn ucClock(uint64_t out[3]);
    IOReturn ucBalloon(WsmBusUserClient *c, uint64_t target, uint64_t maxStep, uint64_t out[5]);
    IOReturn ucMemReport(WsmBusUserClient *c, const struct wsmbus_mem_guest *in, struct wsmbus_mem_host *out);
    IOReturn ucFreeHint(WsmBusUserClient *c, uint64_t maxBytes, uint64_t out[2]);
    void ucGone(WsmBusUserClient *c);

    // ---- bus core callbacks (struct wsmbus_guest_ops; gate held) ----
    static void coreDoorbell(void *ctx, uint32_t chan);
    static uint64_t coreNow(void *ctx);
    static void coreEvent(void *ctx, struct wsmbus_guest *g, int kind, uint32_t chan, int32_t status);

    // ---- for WsmBusHIDDevice ----
    IOReturn hidOutput(uint32_t chan, const void *report, uint32_t len);

private:
    IOPCIDevice *fPci = nullptr;
    bool fOpened = false;
    IOMemoryMap *fBar0Map = nullptr, *fBar1Map = nullptr;
    IODeviceMemory *fBar1Dev = nullptr;          // for per-channel sub-range mappings into user tasks
    IOOptionBits fBar1Cache = kIOMapInhibitCache;
    volatile uint8_t *fRegs = nullptr;
    uint8_t *fShm = nullptr;
    uint64_t fShmSize = 0;
    IOWorkLoop *fWorkLoop = nullptr;
    IOCommandGate *fGate = nullptr;
    IOFilterInterruptEventSource *fIntSrc = nullptr;
    IOTimerEventSource *fTimer = nullptr;
    bool fIntIsMsi = false;
    volatile bool fStopped = false;
    bool fCoreStarted = false;
    bool fHidEnabled = true;
    uint32_t fTicks = 0;

    struct wsmbus_guest *fCore = nullptr;        // ~280 KiB, IOMallocZero'd
    WsmBusUserClient *fOwner[WSMBUS_MAX_CHANNELS] = {};   // user client holding each channel (not retained: ucGone clears)
    // Channels the HOST closed while a user client had them mapped: the mapping stays (and the core holds the CLOSE_ACK)
    // until that client closes the channel or kLingerTicks pass, so a real-time thread (coreaudiod) never faults on a
    // mapping that vanished under it. See docs/wsm-bus.md, "Closing a channel a process has mapped".
    WsmBusUserClient *fLinger[WSMBUS_MAX_CHANNELS] = {};
    uint32_t fLingerUntil[WSMBUS_MAX_CHANNELS] = {};
    void endLinger(uint32_t chan);
    WsmBusHIDDevice *fHid[WSMBUS_MAX_CHANNELS] = {};      // retained
    bool fKernelOwned[WSMBUS_MAX_CHANNELS] = {};

    // ---- balloon (docs/adaptive-memory.md) ----
    WsmBusBalloon *fBalloon = nullptr;           // null: device version 1 (no balloon registers) or no memory
    WsmBusUserClient *fBalloonOwner = nullptr;   // gate; not retained (ucGone clears it)
    uint32_t fBalloonSeen = 0;                   // fTicks of the owner's last BALLOON / MEM_REPORT
    thread_call_t fBalloonCall = nullptr;        // gives everything back off the work loop (watchdog, dead owner)
    volatile bool fBalloonCallBusy = false;
    static void balloonCallThunk(thread_call_param_t p0, thread_call_param_t p1);

    uint64_t rd64(uint32_t off) const { return *(volatile uint64_t *)(fRegs + off); }
    void wr64(uint32_t off, uint64_t v) { *(volatile uint64_t *)(fRegs + off) = v; }

    bool mapBar1();
    bool setupInterrupt();
    void teardown();
    void serviceBus();                           // work loop only
    void drainHid(uint32_t chan);
    void createHid(uint32_t chan);
    void destroyHid(uint32_t chan);
    void onEvent(int kind, uint32_t chan, int32_t status);
    // gate actions (IOCommandGate::Action shape, called through OSMemberFunctionCast)
    IOReturn gatedClock(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedClose(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedDesc(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedDevice(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedGone(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedHidOutput(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedInfo(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedBalloonOwner(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedMemReport(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedMap(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedNotify(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedOpen(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedStartCore(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedStop(void *a0, void *a1, void *a2, void *a3);
    IOReturn gatedWait(void *a0, void *a1, void *a2, void *a3);
    IOReturn serviceBusGated(void *a0, void *a1, void *a2, void *a3);
    static bool userClassAllowed(uint32_t cls);

    static bool filterThunk(OSObject *owner, IOFilterInterruptEventSource *src);
    static void actionThunk(OSObject *owner, IOInterruptEventSource *src, int count);
    static void timerThunk(OSObject *owner, IOTimerEventSource *src);
};
