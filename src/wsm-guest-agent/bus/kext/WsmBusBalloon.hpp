// WsmBusBalloon: the memory balloon of WsmBus.kext (docs/adaptive-memory.md).
//
// INFLATE takes memory away from macOS: wired 2 MiB chunks (IOBufferMemoryDescriptor) that nothing in macOS can use while
// the balloon holds them. Their guest-physical pages are listed to QEMU's wsm-bus-pci (BAL_LIST + BAL_CMD RELEASE) and QEMU
// drops the Windows memory behind them. DEFLATE gives memory back: RECLAIM the pages first (QEMU makes them usable again;
// in DECOMMIT mode this can fail when Windows is out of commit, and then the chunk stays in the balloon), then free them.
//
// The kext decides nothing: wsm-memd (user space, the policy) says how big the balloon should be. The kext only enforces
// limits that keep macOS alive whatever the daemon does: never more than RAM - kKeepFree, and everything back when the
// daemon goes away (see WsmBusPCI: owner, watchdog).
//
// Threading: its own lock, never the work-loop gate (inflating can block for a while when macOS has to free memory first,
// and the bus must keep running meanwhile). Register writes go to BAL_* only, which the work loop never touches.
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSObject.h>

extern "C" {
#include "wsm_bus_proto.h"
#include "wsm_bus_uc.h"
}

class WsmBusBalloon : public OSObject {
    OSDeclareDefaultStructors(WsmBusBalloon)

public:
    // regs = BAR0 (mapped uncached), ram = bytes of RAM macOS has (hw.memsize). nullptr on failure.
    static WsmBusBalloon *create(volatile uint8_t *regs, uint64_t ram);
    void free() override;

    // Move toward `target` bytes, at most `maxStep` bytes in this call. out = the WSMBUS_UC_BALLOON scalars.
    IOReturn adjust(uint64_t target, uint64_t maxStep, uint64_t out[5]);
    // Free-page hint: take up to maxBytes of free memory, RELEASE it to the host, RECLAIM it and free it again at once.
    // out = [bytes handed over now, in all]. kIOReturnUnsupported without RELEASE or in DECOMMIT mode (a RECLAIM there
    // re-commits and can fail).
    IOReturn hint(uint64_t maxBytes, uint64_t out[2]);
    // Give everything back (the owner is gone, the driver stops). Returns the bytes still held (RECLAIM failed).
    uint64_t releaseAll();
    uint64_t bytes() const { return (uint64_t)fChunks * WSMBUS_BALLOON_CHUNK; }
    uint64_t releasedBytes() const;   // reads BAL_PAGES
    uint64_t caps() const { return fCaps; }
    uint64_t maxBytes() const { return (uint64_t)fMaxChunks * WSMBUS_BALLOON_CHUNK; }

    static constexpr uint64_t kKeepFree = 1024ull * 1024 * 1024;   // never take the last 1 GiB, whatever the daemon says
    static constexpr uint32_t kErrNoMemory = 0x100;

private:
    volatile uint8_t *fRegs = nullptr;
    IOLock *fLock = nullptr;
    IOBufferMemoryDescriptor *fList = nullptr;   // one wired page: struct wsmbus_bal_run[WSMBUS_BAL_RUNS_MAX]
    struct wsmbus_bal_run *fRuns = nullptr;
    uint64_t fListPhys = 0;
    uint32_t fNRuns = 0;
    IOBufferMemoryDescriptor **fChunk = nullptr; // [fMaxChunks]; [0, fChunks) are held
    uint32_t fChunks = 0, fMaxChunks = 0;
    uint64_t fCaps = 0;
    uint32_t fLastErr = 0;
    uint64_t fHinted = 0;                        // bytes handed over by free-page hints, in all

    uint64_t rd64(uint32_t off) const { return *(volatile uint64_t *)(fRegs + off); }
    void wr64(uint32_t off, uint64_t v) { *(volatile uint64_t *)(fRegs + off) = v; }
    bool inflateOne();
    bool deflateOne();
    bool tell(IOBufferMemoryDescriptor *md, uint32_t op);   // list every page of md to the host
    bool flush(uint32_t op);
};
