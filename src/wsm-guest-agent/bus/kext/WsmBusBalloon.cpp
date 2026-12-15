// WsmBusBalloon.cpp - see WsmBusBalloon.hpp and docs/adaptive-memory.md.
#include "WsmBusBalloon.hpp"

#define super OSObject
OSDefineMetaClassAndStructors(WsmBusBalloon, OSObject)

WsmBusBalloon *WsmBusBalloon::create(volatile uint8_t *regs, uint64_t ram)
{
    WsmBusBalloon *b = OSTypeAlloc(WsmBusBalloon);
    if (!b) return nullptr;
    if (!b->init()) {
        b->release();
        return nullptr;
    }
    b->fRegs = regs;
    b->fLock = IOLockAlloc();
    b->fCaps = b->rd64(WSMBUS_REG_BAL_CAPS);
    b->fMaxChunks = ram > kKeepFree ? (uint32_t)((ram - kKeepFree) / WSMBUS_BALLOON_CHUNK) : 0;
    // The run list: one wired page that QEMU reads by DMA (bus mastering is on since start()).
    b->fList = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, PAGE_SIZE,
                                                               0xFFFFFFFFFFFFF000ULL);
    if (b->fList && b->fList->prepare() == kIOReturnSuccess) {
        IOByteCount len = 0;
        b->fRuns = (struct wsmbus_bal_run *)b->fList->getBytesNoCopy();
        b->fListPhys = b->fList->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
        if (len < PAGE_SIZE) b->fListPhys = 0;
    }
    if (b->fMaxChunks) {
        b->fChunk = (IOBufferMemoryDescriptor **)IOMalloc(sizeof(IOBufferMemoryDescriptor *) * b->fMaxChunks);
        if (b->fChunk) bzero(b->fChunk, sizeof(IOBufferMemoryDescriptor *) * b->fMaxChunks);
    }
    if (!b->fLock || !b->fRuns || !b->fListPhys || (b->fMaxChunks && !b->fChunk)) {
        b->release();
        return nullptr;
    }
    return b;
}

void WsmBusBalloon::free()
{
    if (fLock) releaseAll();
    if (fChunk) {
        IOFree(fChunk, sizeof(IOBufferMemoryDescriptor *) * fMaxChunks);
        fChunk = nullptr;
    }
    if (fList) {
        fList->complete();
        OSSafeReleaseNULL(fList);
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    super::free();
}

uint64_t WsmBusBalloon::releasedBytes() const
{
    return rd64(WSMBUS_REG_BAL_PAGES) * 4096ull;
}

bool WsmBusBalloon::flush(uint32_t op)
{
    uint64_t st;
    if (!fNRuns) return true;
    wr64(WSMBUS_REG_BAL_LIST, fListPhys);
    wr64(WSMBUS_REG_BAL_CMD, (uint64_t)fNRuns | ((uint64_t)op << 16));   // the host is done when this store returns
    st = rd64(WSMBUS_REG_BAL_STATUS);
    fNRuns = 0;
    if ((uint32_t)st != 0) {
        fLastErr = (uint32_t)st;
        return false;
    }
    return true;
}

bool WsmBusBalloon::tell(IOBufferMemoryDescriptor *md, uint32_t op)
{
    IOByteCount off = 0;
    bool ok = true;
    fNRuns = 0;
    while (off < WSMBUS_BALLOON_CHUNK) {
        IOByteCount len = 0;
        addr64_t pa = md->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
        if (!pa || !len) return false;
        if (len > WSMBUS_BALLOON_CHUNK - off) len = WSMBUS_BALLOON_CHUNK - off;
        // physical runs are page aligned (the chunk is); merge with the previous run when contiguous
        if (fNRuns && fRuns[fNRuns - 1].gpa + (uint64_t)fRuns[fNRuns - 1].pages * 4096 == pa) {
            fRuns[fNRuns - 1].pages += (uint32_t)(len / 4096);
        } else {
            if (fNRuns == WSMBUS_BAL_RUNS_MAX && !flush(op)) ok = false;
            fRuns[fNRuns].gpa = pa;
            fRuns[fNRuns].pages = (uint32_t)(len / 4096);
            fRuns[fNRuns].flags = 0;
            fNRuns++;
        }
        off += len;
    }
    if (!flush(op)) ok = false;
    return ok;
}

bool WsmBusBalloon::inflateOne()
{
    if (fChunks >= fMaxChunks) return false;
    // Wired, kernel-mapped, physically scattered: macOS has to find 2 MiB of free pages, evicting file cache (or, if
    // the daemon misjudged, compressing) first. That is the point: those pages are now the host's.
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, WSMBUS_BALLOON_CHUNK, PAGE_SIZE);
    if (!md) {
        fLastErr = kErrNoMemory;
        return false;
    }
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        fLastErr = kErrNoMemory;
        return false;
    }
    fChunk[fChunks++] = md;
    // Hold it even if the host could not drop it (BAL_CAPS without RELEASE, a failed call): the daemon asked for macOS
    // to have less, and the host's count (BAL_PAGES) shows what Windows actually got back.
    if (fCaps & WSMBUS_BAL_CAP_RELEASE) {
        // Trim modes: the pages stay in Windows' section and go to its compression store or pagefile. Zeroes compress
        // to nothing and keep macOS data out of the pagefile. 2 MiB of memset, against the fault the host takes anyway.
        if (fCaps & WSMBUS_BAL_CAP_ZERO) bzero(md->getBytesNoCopy(), WSMBUS_BALLOON_CHUNK);
        tell(md, WSMBUS_BAL_OP_RELEASE);
    }
    return true;
}

bool WsmBusBalloon::deflateOne()
{
    if (!fChunks) return false;
    IOBufferMemoryDescriptor *md = fChunk[fChunks - 1];
    // RECLAIM before macOS may touch the pages again. In DECOMMIT mode a failure means Windows could not commit them:
    // keep the chunk (macOS never sees a page without memory behind it) and try again on the next call.
    if ((fCaps & WSMBUS_BAL_CAP_RELEASE) && !tell(md, WSMBUS_BAL_OP_RECLAIM)) return false;
    fChunk[--fChunks] = nullptr;
    md->complete();
    md->release();
    return true;
}

IOReturn WsmBusBalloon::adjust(uint64_t target, uint64_t maxStep, uint64_t out[5])
{
    IOLockLock(fLock);
    uint64_t want = target / WSMBUS_BALLOON_CHUNK, steps = maxStep / WSMBUS_BALLOON_CHUNK;
    if (want > fMaxChunks) want = fMaxChunks;
    // maxStep 0 = only report (wsm-memd asks this at start); otherwise at least one chunk moves
    if (!steps && maxStep) steps = 1;
    fLastErr = 0;
    while (steps-- && fChunks != want) {
        if (fChunks < want ? !inflateOne() : !deflateOne()) break;
    }
    out[0] = bytes();
    out[1] = releasedBytes();
    out[2] = fCaps;
    out[3] = fLastErr;
    out[4] = maxBytes();
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn WsmBusBalloon::hint(uint64_t maxBytes, uint64_t out[2])
{
    const uint32_t mode = (uint32_t)(fCaps >> 32);
    if (!(fCaps & WSMBUS_BAL_CAP_RELEASE) || mode == WSMBUS_BAL_MODE_DECOMMIT) return kIOReturnUnsupported;
    IOLockLock(fLock);
    // The free slots of fChunk past the balloon hold the chunks while the pass runs (no allocation of our own).
    uint64_t want = maxBytes / WSMBUS_BALLOON_CHUNK, done = 0;
    uint32_t n = 0;
    if (want > fMaxChunks - fChunks) want = fMaxChunks - fChunks;
    // Take them all first: freeing one before taking the next would hand over the same 2 MiB again and again.
    while (n < want) {
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, WSMBUS_BALLOON_CHUNK, PAGE_SIZE);
        if (!md) break;
        if (md->prepare() != kIOReturnSuccess) {
            md->release();
            break;
        }
        fChunk[fChunks + n++] = md;
    }
    // No zeroing (unlike the balloon): the pages are macOS's free memory, nothing of value is in them, and a write
    // would only bring them back into QEMU's working set.
    for (uint32_t i = 0; i < n; i++)
        if (tell(fChunk[fChunks + i], WSMBUS_BAL_OP_RELEASE)) done += WSMBUS_BALLOON_CHUNK;
    // RECLAIM cannot fail outside DECOMMIT mode (the pages come back by themselves on the next touch); it clears the
    // host's count. Then macOS has them again.
    for (uint32_t i = 0; i < n; i++) {
        IOBufferMemoryDescriptor *md = fChunk[fChunks + i];
        fChunk[fChunks + i] = nullptr;
        tell(md, WSMBUS_BAL_OP_RECLAIM);
        md->complete();
        md->release();
    }
    fHinted += done;
    out[0] = done;
    out[1] = fHinted;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

uint64_t WsmBusBalloon::releaseAll()
{
    IOLockLock(fLock);
    uint32_t tries = 3;
    while (fChunks && tries) {
        if (!deflateOne()) {
            tries--;
            IOSleep(100);
        }
    }
    uint64_t left = bytes();
    IOLockUnlock(fLock);
    if (left) IOLog("WsmBusBalloon: %llu MiB could not be given back (the host refused RECLAIM)\n", left >> 20);
    return left;
}
