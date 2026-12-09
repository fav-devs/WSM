// WsmFsPCI: IOKit driver for QEMU's wsm-fs-pci (PCI 1234:5747). Maps the registers (BAR0) and the shared slot
// window (BAR1), wires the completion interrupt, and publishes a wsmfs_chan that the "wsmfs" VFS mounts use.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>

extern "C" {
#include "wsm_fs_proto.h"
#include "wsmfs_chan.h"
}

class WsmFsPCI : public IOService {
    OSDeclareDefaultStructors(WsmFsPCI)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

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
