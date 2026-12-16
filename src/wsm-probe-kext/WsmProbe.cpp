// WsmProbe.kext: measures the guest<->host round-trip floor and the shared-memory bulk path against QEMU's
// wsm-probe-pci (packaging/qemu/virtio-fs-wsm/wsm-probe-pci.c). Measurement only: it touches nothing but its own
// device. Results: IORegistry property "WsmProbeResults" on the WsmProbe object and the kernel log (IOLog).
// Every wait is bounded: a missing device response aborts that test after kRespTimeoutNs, and each test stops
// early after kTestBudgetNs (results for the samples taken so far are still reported).

#include "WsmProbe.hpp"
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <stdarg.h>
#include <string.h>

#define super IOService
OSDefineMetaClassAndStructors(WsmProbe, IOService)

namespace {

// BAR0 registers (see wsm-probe-pci.c)
enum : uint32_t {
    R_DOORBELL = 0x00, R_RSP_SEQ = 0x08, R_CTRL = 0x10, R_IRQ_ACK = 0x18, R_FILL = 0x20, R_FILL_DONE = 0x28,
    R_ID = 0x30, R_POLL_ECHOS = 0x38, R_DOORBELLS = 0x40, R_IRQ_MODE = 0x48,
};
enum : uint32_t { RING_REQ = 0, RING_RSP = 64, RING_DB_RSP = 128 };
enum : uint64_t { CTRL_POLL = 1, CTRL_IRQ = 2 };
constexpr uint32_t kProbeId = 0x57465052;          // 'WFPR'

constexpr uint64_t kRespTimeoutNs = 5000000000ULL; // one missing response aborts the test
constexpr uint64_t kTestBudgetNs = 20000000000ULL; // a slow but working path is truncated, not aborted
constexpr uint32_t kIrqN = 20000;
constexpr uint32_t kSpinN = 100000;
constexpr uint32_t kPollN = 100000;
constexpr uint32_t kMmioN = 100000;
constexpr uint32_t kMaxN = 100000;
constexpr size_t kBulkBytes = 16u << 20;
constexpr size_t kBulkBytesUncached = 1u << 20;     // UC reads can be ~100x slower; keep the test short
constexpr uint64_t kBulkBudgetNs = 1000000000ULL;   // per direction per cache mode

mach_timebase_info_data_t gTb;

inline uint64_t now() { return mach_absolute_time(); }
inline uint64_t toNs(uint64_t t) { return gTb.denom ? t * gTb.numer / gTb.denom : t; }
inline void cpuPause() { __asm__ __volatile__("pause" ::: "memory"); }
inline void sfence() { __asm__ __volatile__("sfence" ::: "memory"); }
inline void mfence() { __asm__ __volatile__("mfence" ::: "memory"); }

inline uint64_t ldv64(volatile void *p) { return *(volatile uint64_t *)p; }
inline void stv64(volatile void *p, uint64_t v) { *(volatile uint64_t *)p = v; }

inline uint8_t pat(size_t i) { return (uint8_t)(i * 7 + 3); }

void heapSort(uint64_t *a, uint32_t n)
{
    if (n < 2) return;
    auto sift = [a](uint32_t i, uint32_t len) {
        for (;;) {
            uint32_t l = 2 * i + 1, m = i;
            if (l < len && a[l] > a[m]) m = l;
            if (l + 1 < len && a[l + 1] > a[m]) m = l + 1;
            if (m == i) return;
            uint64_t t = a[i]; a[i] = a[m]; a[m] = t;
            i = m;
        }
    };
    for (uint32_t i = n / 2; i-- > 0;) sift(i, n);
    for (uint32_t end = n - 1; end > 0; end--) {
        uint64_t t = a[0]; a[0] = a[end]; a[end] = t;
        sift(0, end);
    }
}

// samples are in mach ticks; returns "n=.. min=.. med=.. p99=.. max=.. us"
struct Stats { uint32_t n; uint64_t minNs, medNs, p99Ns, maxNs, meanNs; };
Stats stats(uint64_t *s, uint32_t n)
{
    Stats r = {};
    r.n = n;
    if (!n) return r;
    heapSort(s, n);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < n; i++) sum += s[i];
    r.minNs = toNs(s[0]);
    r.medNs = toNs(s[n / 2]);
    r.p99Ns = toNs(s[(uint32_t)(((uint64_t)n * 99) / 100)]);
    r.maxNs = toNs(s[n - 1]);
    r.meanNs = toNs(sum / n);
    return r;
}

uint64_t *gSamples = nullptr;   // kMaxN entries, only used by the single measurement thread
uint64_t *gSamples2 = nullptr;

} // namespace

#define US(ns) (unsigned long long)((ns) / 1000), (unsigned long long)((ns) % 1000)

// ---------------------------------------------------------------------------------------------------------------
// register access (BAR0 is mapped uncached; every access is one VM exit)

uint64_t WsmProbe::rd64(uint32_t off) const { return ldv64(fRegs + off); }
void WsmProbe::wr64(uint32_t off, uint64_t v) { stv64(fRegs + off, v); }
uint32_t WsmProbe::rd32(uint32_t off) const { return *(volatile uint32_t *)(fRegs + off); }

void WsmProbe::say(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int rc = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (rc < 0) return;
    size_t n = (size_t)rc < sizeof(line) ? (size_t)rc : sizeof(line) - 1;
    IOLog("WsmProbe: %s\n", line);
    if (fReport && fReportLen + n + 2 < fReportCap) {
        memcpy(fReport + fReportLen, line, n);
        fReportLen += n;
        fReport[fReportLen++] = '\n';
        fReport[fReportLen] = 0;
        setProperty("WsmProbeResults", fReport);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// lifecycle

bool WsmProbe::start(IOService *provider)
{
    if (!super::start(provider)) return false;

    clock_timebase_info(&gTb);
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fPci->retain();
    fLock = IOLockAlloc();
    fReportCap = 16384;
    fReport = (char *)IOMallocZeroData(fReportCap);
    gSamples = (uint64_t *)IOMallocData(sizeof(uint64_t) * kMaxN);
    gSamples2 = (uint64_t *)IOMallocData(sizeof(uint64_t) * kMaxN);
    if (!fLock || !fReport || !gSamples || !gSamples2) goto fail;

    if (!fPci->open(this)) {
        IOLog("WsmProbe: provider open failed\n");
        goto fail;
    }
    fOpened = true;
    fPci->setMemoryEnable(true);
    fPci->setBusLeadEnable(true);

    fRegsMap = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!fRegsMap || fRegsMap->getLength() < 4096) {
        IOLog("WsmProbe: cannot map BAR0\n");
        goto fail;
    }
    fRegs = (volatile uint8_t *)fRegsMap->getVirtualAddress();
    if (rd32(R_ID) != kProbeId) {
        IOLog("WsmProbe: bad ID 0x%08x\n", rd32(R_ID));
        goto fail;
    }
    wr64(R_CTRL, 0);
    wr64(R_IRQ_ACK, 1);

    say("WsmProbe v1: device 1234:5746 id ok, timebase %u/%u", gTb.numer, gTb.denom);
    if (!setupInterrupt()) say("interrupt setup failed: interrupt test will be skipped");

    retain();                     // released by the thread when it ends
    fThreadRunning = true;
    if (kernel_thread_start(&WsmProbe::threadMain, this, &fThread) != KERN_SUCCESS) {
        fThreadRunning = false;
        release();
        say("kernel_thread_start failed");
    } else {
        thread_deallocate(fThread);
        fThread = nullptr;
    }
    registerService();
    return true;

fail:
    stop(provider);
    return false;
}

bool WsmProbe::setupInterrupt()
{
    int idx = -1, type = 0;
    for (int i = 0; i < 8; i++) {
        if (fPci->getInterruptType(i, &type) != kIOReturnSuccess) break;
        if (type & kIOInterruptTypePCIMessaged) { idx = i; break; }
    }
    if (idx < 0 && fPci->configureInterrupts(kIOInterruptTypePCIMessaged, 1, 1, 0) == kIOReturnSuccess) {
        for (int i = 0; i < 8; i++) {
            if (fPci->getInterruptType(i, &type) != kIOReturnSuccess) break;
            if (type & kIOInterruptTypePCIMessaged) { idx = i; break; }
        }
    }
    fIntIsMsi = idx >= 0;
    if (idx < 0) idx = 0;   // legacy INTx is index 0
    fIntIndex = idx;

    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) return false;
    fIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(
        this, &WsmProbe::actionThunk, &WsmProbe::filterThunk, fPci, idx);
    if (!fIntSrc) return false;
    if (fWorkLoop->addEventSource(fIntSrc) != kIOReturnSuccess) {
        fIntSrc->release();
        fIntSrc = nullptr;
        return false;
    }
    fIntSrc->enable();
    say("interrupt: index %d, %s", idx, fIntIsMsi ? "MSI" : "legacy INTx (level)");
    return true;
}

// primary interrupt context: stamp and (INTx only) deassert; no locks, no allocation
bool WsmProbe::filterThunk(OSObject *owner, IOFilterInterruptEventSource *)
{
    WsmProbe *me = (WsmProbe *)owner;
    me->fIrqStamp = now();
    if (!me->fIntIsMsi) {
        if (!(me->rd64(R_IRQ_ACK) & 1)) return false;   // shared line, not ours
        me->wr64(R_IRQ_ACK, 1);
    }
    return true;
}

// work-loop thread: publish and wake the measuring thread
void WsmProbe::actionThunk(OSObject *owner, IOInterruptEventSource *, int)
{
    WsmProbe *me = (WsmProbe *)owner;
    IOLockLock(me->fLock);
    me->fIrqCount++;
    IOLockWakeup(me->fLock, (event_t)&me->fIrqCount, false);
    IOLockUnlock(me->fLock);
}

void WsmProbe::stop(IOService *provider)
{
    fStopping = true;
    if (fLock) {
        IOLockLock(fLock);
        while (fThreadRunning) IOLockSleep(fLock, (event_t)&fThreadRunning, THREAD_UNINT);
        IOLockUnlock(fLock);
    }
    if (fRegs) {
        wr64(R_CTRL, 0);
        wr64(R_IRQ_ACK, 1);
    }
    if (fIntSrc) {
        fIntSrc->disable();
        if (fWorkLoop) fWorkLoop->removeEventSource(fIntSrc);
        fIntSrc->release();
        fIntSrc = nullptr;
    }
    OSSafeReleaseNULL(fWorkLoop);
    fRegs = nullptr;
    OSSafeReleaseNULL(fRegsMap);
    if (fOpened) {
        fPci->close(this);
        fOpened = false;
    }
    super::stop(provider);
}

void WsmProbe::free()
{
    if (gSamples) { IOFreeData(gSamples, sizeof(uint64_t) * kMaxN); gSamples = nullptr; }
    if (gSamples2) { IOFreeData(gSamples2, sizeof(uint64_t) * kMaxN); gSamples2 = nullptr; }
    if (fReport) { IOFreeData(fReport, fReportCap); fReport = nullptr; }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    OSSafeReleaseNULL(fPci);
    super::free();
}

void WsmProbe::threadMain(void *arg, wait_result_t)
{
    WsmProbe *me = (WsmProbe *)arg;
    IOSleep(2000);
    if (!me->fStopping) me->runAll();
    IOLockLock(me->fLock);
    me->fThreadRunning = false;
    IOLockWakeup(me->fLock, (event_t)&me->fThreadRunning, false);
    IOLockUnlock(me->fLock);
    me->release();
    // returning from a kernel_thread_start continuation terminates the thread
}

void WsmProbe::runAll()
{
    say("--- all times in microseconds (us); n = samples taken");
    testMmioRead();
    if (fStopping) return;
    if (fIntSrc) testDoorbellIrq();
    if (fStopping) return;
    testDoorbellSpin(kIOMapInhibitCache, "uncached");
    testDoorbellSpin(kIOMapCopybackCache, "writeback");
    if (fStopping) return;
    testPolling(kIOMapInhibitCache, "uncached");
    testPolling(kIOMapCopybackCache, "writeback");
    if (fStopping) return;
    testBulk(kIOMapCopybackCache, "writeback");
    testBulk(kIOMapWriteCombineCache, "write-combine");
    testBulk(kIOMapWriteThruCache, "write-through");
    testBulk(kIOMapInhibitCache, "uncached");
    wr64(R_CTRL, 0);
    say("device counters: doorbells=%llu poll_echos=%llu irq_mode=%llu irqs_seen=%llu",
        (unsigned long long)rd64(R_DOORBELLS), (unsigned long long)rd64(R_POLL_ECHOS),
        (unsigned long long)rd64(R_IRQ_MODE), (unsigned long long)fIrqCount);
    say("--- done");
}

#define REPORT(label, st) \
    say("%s: n=%u min=%llu.%03llu med=%llu.%03llu p99=%llu.%03llu max=%llu.%03llu mean=%llu.%03llu", label, (st).n, \
        US((st).minNs), US((st).medNs), US((st).p99Ns), US((st).maxNs), US((st).meanNs))

// ---------------------------------------------------------------------------------------------------------------
// (5) one MMIO register read = one full VM exit to QEMU userspace and back

void WsmProbe::testMmioRead()
{
    uint32_t n = 0;
    uint64_t t0 = now(), bad = 0;
    for (; n < kMmioN; n++) {
        uint64_t a = now();
        uint32_t v = rd32(R_ID);
        uint64_t b = now();
        if (v != kProbeId) bad++;
        gSamples[n] = b - a;
        if (toNs(b - t0) > kTestBudgetNs || fStopping) { n++; break; }
    }
    Stats st = stats(gSamples, n);
    REPORT("(5) mmio-read BAR0.ID (VM exit cost)", st);
    if (bad) say("(5) WARNING: %llu reads returned a wrong ID", (unsigned long long)bad);
}

// ---------------------------------------------------------------------------------------------------------------
// (1) doorbell write -> device raises the interrupt -> filter (primary ctx) -> work loop action -> this thread wakes

void WsmProbe::testDoorbellIrq()
{
    uint32_t n = 0, timeouts = 0;
    uint64_t seq = 0x10000;
    uint64_t t0 = now();

    wr64(R_CTRL, CTRL_IRQ);
    for (; n < kIrqN && !fStopping; n++) {
        uint64_t deadline;
        clock_interval_to_deadline((uint32_t)(kRespTimeoutNs / 1000000ULL), kMillisecondScale, &deadline);
        IOLockLock(fLock);
        uint64_t base = fIrqCount;
        uint64_t a = now();
        wr64(R_DOORBELL, ++seq);
        bool ok = true;
        while (fIrqCount == base) {
            if (IOLockSleepDeadline(fLock, (event_t)&fIrqCount, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                fIrqCount == base) {
                ok = false;
                break;
            }
        }
        uint64_t b = now();
        uint64_t f = fIrqStamp;
        IOLockUnlock(fLock);
        if (!ok) { timeouts++; break; }
        gSamples[n] = b - a;
        gSamples2[n] = f > a ? f - a : 0;
        if (toNs(b - t0) > kTestBudgetNs) { n++; break; }
    }
    wr64(R_CTRL, 0);
    wr64(R_IRQ_ACK, 1);
    if (timeouts) say("(1) ABORTED: no interrupt within %llu ms after %u samples (irq index %d, %s)",
                      (unsigned long long)(kRespTimeoutNs / 1000000ULL), n, fIntIndex, fIntIsMsi ? "MSI" : "INTx");
    Stats full = stats(gSamples, n);
    Stats filt = stats(gSamples2, n);
    REPORT(fIntIsMsi ? "(1) doorbell+MSI round trip, thread woken" : "(1) doorbell+INTx round trip, thread woken", full);
    REPORT("(1a) doorbell -> filter routine entry (interrupt delivery)", filt);
}

// ---------------------------------------------------------------------------------------------------------------
// (2) doorbell write, then spin on DB_RSP in BAR1 (no interrupt). The device echoes synchronously inside the MMIO
// write, so this is "one MMIO write exit + a RAM read" - the doorbell cost without any interrupt.

void WsmProbe::testDoorbellSpin(IOOptionBits ringCache, const char *label)
{
    IOMemoryMap *m = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1, ringCache);
    if (!m) { say("(2) %s: mapping BAR1 failed", label); return; }
    volatile uint8_t *ring = (volatile uint8_t *)m->getVirtualAddress();
    uint32_t n = 0;
    bool aborted = false;
    uint64_t seq = 0x200000, t0 = now();

    wr64(R_CTRL, 0);
    for (; n < kSpinN && !fStopping; n++) {
        uint64_t a = now();
        wr64(R_DOORBELL, ++seq);
        while (ldv64(ring + RING_DB_RSP) != seq) {
            cpuPause();
            if (toNs(now() - a) > kRespTimeoutNs) { aborted = true; break; }
        }
        uint64_t b = now();
        if (aborted) break;
        gSamples[n] = b - a;
        if (toNs(b - t0) > kTestBudgetNs) { n++; break; }
    }
    m->release();
    if (aborted) say("(2) %s: ABORTED, DB_RSP never matched after %u samples", label, n);
    char l[96];
    snprintf(l, sizeof(l), "(2) doorbell + spin on BAR1.DB_RSP [%s]", label);
    Stats st = stats(gSamples, n);
    REPORT(l, st);
}

// ---------------------------------------------------------------------------------------------------------------
// (3) pure shared-memory polling: guest writes REQ_SEQ into BAR1 RAM, a QEMU host thread spinning on it copies it
// to RSP_SEQ; no MMIO exit and no interrupt on the measured path.

void WsmProbe::testPolling(IOOptionBits ringCache, const char *label)
{
    IOMemoryMap *m = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress1, ringCache);
    if (!m) { say("(3) %s: mapping BAR1 failed", label); return; }
    volatile uint8_t *ring = (volatile uint8_t *)m->getVirtualAddress();
    uint32_t n = 0;
    bool aborted = false;
    uint64_t seq = ldv64(ring + RING_RSP) + 0x1000000, t0 = now();

    wr64(R_CTRL, CTRL_POLL);
    // warm-up: wait for the host thread to come out of its condition variable
    for (int w = 0; w < 100 && !aborted; w++) {
        uint64_t a = now();
        stv64(ring + RING_REQ, ++seq);
        while (ldv64(ring + RING_RSP) != seq) {
            cpuPause();
            if (toNs(now() - a) > kRespTimeoutNs) { aborted = true; break; }
        }
    }
    for (; !aborted && n < kPollN && !fStopping; n++) {
        uint64_t a = now();
        stv64(ring + RING_REQ, ++seq);
        while (ldv64(ring + RING_RSP) != seq) {
            cpuPause();
            if (toNs(now() - a) > kRespTimeoutNs) { aborted = true; break; }
        }
        uint64_t b = now();
        if (aborted) break;
        gSamples[n] = b - a;
        if (toNs(b - t0) > kTestBudgetNs) { n++; break; }
    }
    wr64(R_CTRL, 0);
    m->release();
    if (aborted) say("(3) %s: ABORTED, host polling thread did not answer within 5 s (after %u samples)", label, n);
    char l[96];
    snprintf(l, sizeof(l), "(3) shared-memory polling round trip [%s]", label);
    Stats st = stats(gSamples, n);
    REPORT(l, st);
}

// ---------------------------------------------------------------------------------------------------------------
// (4) bulk: host fills BAR2, guest copies BAR2 -> kernel buffer (read) and kernel buffer -> BAR2 (write)

void WsmProbe::testBulk(IOOptionBits bulkCache, const char *label)
{
    const size_t size = (bulkCache == kIOMapInhibitCache) ? kBulkBytesUncached : kBulkBytes;
    IOBufferMemoryDescriptor *bmd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut, size, PAGE_SIZE);
    if (!bmd) { say("(4) %s: no %lu-byte kernel buffer", label, (unsigned long)size); return; }
    uint8_t *buf = (uint8_t *)bmd->getBytesNoCopy();
    IOMemoryMap *m = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2, bulkCache);
    if (!m || m->getLength() < size) {
        say("(4) %s: mapping BAR2 failed (len %llu)", label, m ? (unsigned long long)m->getLength() : 0ULL);
        if (m) m->release();
        bmd->release();
        return;
    }
    uint8_t *bar = (uint8_t *)m->getVirtualAddress();

    // host fill, bounded wait for FILL_DONE
    uint64_t a = now();
    wr64(R_FILL, size);
    while (rd64(R_FILL_DONE) != 1) {
        cpuPause();
        if (toNs(now() - a) > kRespTimeoutNs) break;
    }
    uint64_t fillNs = toNs(now() - a);
    if (rd64(R_FILL_DONE) != 1) {
        say("(4) %s: ABORTED, FILL_DONE not set within 5 s", label);
        m->release();
        bmd->release();
        return;
    }

    // read: BAR2 -> kernel buffer; first copy is verified byte by byte
    uint64_t rdBytes = 0, rdTicks = 0, firstTicks = 0;
    uint32_t reps = 0;
    while (!fStopping) {
        uint64_t s = now();
        memcpy(buf, bar, size);
        uint64_t e = now();
        if (!reps) firstTicks = e - s;
        rdTicks += e - s;
        rdBytes += size;
        reps++;
        if (toNs(rdTicks) > kBulkBudgetNs || reps >= 64) break;
    }
    size_t mism = 0;
    for (size_t i = 0; i < size; i++) if (buf[i] != pat(i)) mism++;

    // write: kernel buffer -> BAR2
    uint64_t wrBytes = 0, wrTicks = 0;
    uint32_t wreps = 0;
    while (!fStopping) {
        uint64_t s = now();
        memcpy(bar, buf, size);
        sfence();       // drains write-combining buffers; harmless otherwise
        uint64_t e = now();
        wrTicks += e - s;
        wrBytes += size;
        wreps++;
        if (toNs(wrTicks) > kBulkBudgetNs || wreps >= 64) break;
    }
    mfence();
    m->release();
    bmd->release();

    uint64_t rdNs = toNs(rdTicks), wrNs = toNs(wrTicks), firstNs = toNs(firstTicks);
    say("(4) bulk [%s] %lu KiB x%u: read %llu MB/s (first copy %llu MB/s), write x%u %llu MB/s, host fill %llu.%03llu ms, "
        "verify %s (%lu bad bytes)",
        label, (unsigned long)(size >> 10), reps,
        (unsigned long long)(rdNs ? rdBytes * 1000 / rdNs : 0),
        (unsigned long long)(firstNs ? (uint64_t)size * 1000 / firstNs : 0),
        wreps, (unsigned long long)(wrNs ? wrBytes * 1000 / wrNs : 0),
        US(fillNs), mism ? "FAILED" : "ok", (unsigned long)mism);
}
