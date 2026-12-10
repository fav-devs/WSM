// WsmFsPCI: IOKit driver for QEMU's wsm-fs-pci (PCI 1234:5747). Maps the registers (BAR0) and the shared slot
// window (BAR1), wires the completion interrupt, and publishes a wsmfs_chan that the "wsmfs" VFS mounts use.
// If the device advertises the reverse channel, it also serves one WsmFsRevUserClient (wsm_fs_uc.h) at a time.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>

extern "C" {
#include "wsm_fs_proto.h"
#include "wsmfs_chan.h"
}

class WsmFsRevUserClient;

class WsmFsPCI : public IOService {
    OSDeclareDefaultStructors(WsmFsPCI)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;

    // Reverse channel, for WsmFsRevUserClient only. Thread context only (they take fRevLock, never held by the
    // interrupt filter). `uc` must be the current owner, else kIOReturnNotOpen; after stop(): kIOReturnNotAttached.
    // No register and no BAR mapping is touched unless the device is still started (checked under fRevLock;
    // stop() flips fRevStopped under the same lock before anything is torn down).
    bool revStopped() const { return __atomic_load_n(&fRevStopped, __ATOMIC_ACQUIRE); }
    volatile uint64_t *revGenAddr() { return &fRevGen; }   // wait event + generation counter (bumped by the filter)
    uint64_t revGen() const { return __atomic_load_n(&fRevGen, __ATOMIC_SEQ_CST); }
    IOReturn revInfo(WsmFsRevUserClient *uc, uint64_t out[5]);
    IOReturn revSetIrq(WsmFsRevUserClient *uc, bool on);
    IOReturn revKick(WsmFsRevUserClient *uc);
    IOReturn revCopyMemory(WsmFsRevUserClient *uc, IOMemoryDescriptor **out);   // +1 reference on success
    bool revIsOwner(WsmFsRevUserClient *uc) const { return __atomic_load_n(&fRevOwner, __ATOMIC_ACQUIRE) == uc; }
    void revDetach(WsmFsRevUserClient *uc);   // RCTRL = 0 and free the slot if uc owns it; idempotent

private:
    IOPCIDevice *fPci = nullptr;
    bool fOpened = false;
    IOMemoryMap *fBar0Map = nullptr;            // uncached registers
    IOMemoryMap *fBar1Map = nullptr;            // slot window
    volatile uint8_t *fRegs = nullptr;
    uint8_t *fBar1 = nullptr;
    const char *fBar1Mode = "none";
    IOWorkLoop *fWorkLoop = nullptr;
    IOFilterInterruptEventSource *fIntSrc = nullptr;
    bool fIntIsMsi = false;
    int fIntIndex = -1;
    uint32_t fNslots = 0;
    struct wsmfs_chan *fChan = nullptr;         // our reference (dropped in stop)
    volatile bool fStopped = false;

    // Reverse channel (wsm_fs_proto.h "REVERSE CHANNEL", wsm_fs_uc.h)
    IOLock *fRevLock = nullptr;                 // serialises RCTRL/RDOORBELL writes, owner release and stop()
    bool fRevAvail = false;                     // FEATURES/ROFF/RSIZE matched at start(); constant afterwards
    uint64_t fRevFeatures = 0, fRevOff = 0, fRevSize = 0;   // as read at start() (0 on an old device)
    WsmFsRevUserClient *fRevOwner = nullptr;    // the one user client (not retained; it detaches before free)
    volatile bool fRevIrq = false;              // RCTRL.IRQ as last written by us (read by the filter)
    volatile bool fRevStopped = false;          // set under fRevLock at the start of stop(): no more register access
    volatile uint64_t fRevGen = 0;              // +1 per reverse interrupt (filter); the WAIT event address

    void revProbe();
    void revShutdown();

    uint64_t rd64(uint32_t off) const { return *(volatile uint64_t *)(fRegs + off); }
    void wr64(uint32_t off, uint64_t v) { *(volatile uint64_t *)(fRegs + off) = v; }
    void writeCtrl();

    bool mapBar1();
    bool setupInterrupt();
    void teardownInterrupt();
    void releaseMappings();

    static bool filterThunk(OSObject *owner, IOFilterInterruptEventSource *src);
    static void actionThunk(OSObject *owner, IOInterruptEventSource *src, int count);

    // wsmfs_chan_ops callbacks (ctx = this)
    static void opKick(void *ctx);
    static uint64_t opReadEpoch(void *ctx);
    static void opSetHostPoll(void *ctx, int on);
    static void opDestroy(void *ctx);
};
