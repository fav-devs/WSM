// WsmProbe.kext: measurement-only driver for QEMU's wsm-probe-pci (1234:5746). See README.md.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread.h>

class WsmProbe : public IOService {
    OSDeclareDefaultStructors(WsmProbe)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fRegsMap = nullptr;            // BAR0, uncached
    volatile uint8_t *fRegs = nullptr;
    IOWorkLoop *fWorkLoop = nullptr;
    IOFilterInterruptEventSource *fIntSrc = nullptr;
    int fIntIndex = -1;
    bool fIntIsMsi = false;
    bool fOpened = false;

    IOLock *fLock = nullptr;
    volatile uint64_t fIrqStamp = 0;             // mach_absolute_time in the filter (primary interrupt)
    volatile uint64_t fIrqCount = 0;
    volatile bool fStopping = false;
    bool fThreadRunning = false;
    thread_t fThread = nullptr;

    char *fReport = nullptr;                     // results text
    size_t fReportLen = 0, fReportCap = 0;

    // register access
    uint64_t rd64(uint32_t off) const;
    void wr64(uint32_t off, uint64_t v);
    uint32_t rd32(uint32_t off) const;

    bool setupInterrupt();
    static bool filterThunk(OSObject *owner, IOFilterInterruptEventSource *src);
    static void actionThunk(OSObject *owner, IOInterruptEventSource *src, int count);

    static void threadMain(void *arg, wait_result_t wr);
    void runAll();
    void say(const char *fmt, ...) __printflike(2, 3);

    // tests
    void testMmioRead();
    void testDoorbellIrq();
    void testDoorbellSpin(IOOptionBits ringCache, const char *label);
    void testPolling(IOOptionBits ringCache, const char *label);
    void testBulk(IOOptionBits bulkCache, const char *label);
};
