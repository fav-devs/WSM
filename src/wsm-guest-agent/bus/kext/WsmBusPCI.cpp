// WsmBusPCI.cpp - see WsmBusPCI.hpp and docs/wsm-bus.md.
//
// Threading: everything that touches the bus core (struct wsmbus_guest) runs with the work-loop gate held: the interrupt
// action, the 1 s safety timer and every user-client call (through fGate->runAction). The gate is recursive, so an
// IOHIDDevice that calls setReport from inside handleReport (caps-lock LED) re-enters safely.
// Start: open the provider, map BAR0 uncached + check 'WBUS', map BAR1 (write-back first, like WsmFsPCI), start the core
// (guest_epoch = a fresh value per boot/start), CTRL = ENABLE | IRQ_ENABLE, service once, register for user clients.
#include "WsmBusPCI.hpp"
#include "WsmBusUserClient.hpp"
#include "WsmBusHIDDevice.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <sys/sysctl.h>

#define super IOService
OSDefineMetaClassAndStructors(WsmBusPCI, IOService)

namespace {
constexpr uint32_t kOpenTimeoutMs = 3000;
constexpr uint32_t kTimerMs = 1000;
constexpr uint32_t kPingEvery = 10;   // timer ticks
constexpr uint32_t kLingerTicks = 2;  // a process gets 1-2 s to let go of a channel the host closed

struct GateArgs {
    WsmBusUserClient *c;
    uint32_t chan, gen, cls, plen, timeout;
    const void *params;
    void *out;
    uint64_t *o;
    uint32_t *len;
    int32_t *status;
    task_t task;
    uint64_t mask;
};
}

static const struct wsmbus_guest_ops kOps = { &WsmBusPCI::coreDoorbell, &WsmBusPCI::coreNow, &WsmBusPCI::coreEvent };

bool WsmBusPCI::start(IOService *provider)
{
    uint64_t id;
    uint32_t epoch;

    if (!super::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fPci->retain();
    if (!fPci->open(this)) {
        IOLog("WsmBusPCI: provider open failed\n");
        goto fail;
    }
    fOpened = true;
    fPci->setMemoryEnable(true);
    fPci->setBusLeadEnable(true);

    fBar0Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!fBar0Map || fBar0Map->getLength() < 0x40) {
        IOLog("WsmBusPCI: cannot map BAR0\n");
        goto fail;
    }
    fRegs = (volatile uint8_t *)fBar0Map->getVirtualAddress();
    id = rd64(WSMBUS_REG_ID);
    // Version 1 = the bus only; 2 = + the balloon registers. A newer QEMU with more registers still speaks version 2.
    if ((uint32_t)id != WSMBUS_ID_MAGIC || (uint32_t)(id >> 32) < 1) {
        IOLog("WsmBusPCI: bad ID register 0x%016llx\n", id);
        goto fail;
    }
    if ((uint32_t)(id >> 32) >= 2) {
        uint64_t ram = 0;
        size_t len = sizeof(ram);
        if (sysctlbyname("hw.memsize", &ram, &len, nullptr, 0) == 0 && ram) fBalloon = WsmBusBalloon::create(fRegs, ram);
        fBalloonCall = thread_call_allocate(&WsmBusPCI::balloonCallThunk, this);
        if (fBalloon) {
            setProperty("WsmBusBalloonCaps", fBalloon->caps(), 64);
            setProperty("WsmBusBalloonMax", fBalloon->maxBytes(), 64);
        } else {
            IOLog("WsmBusPCI: balloon unavailable (adaptive memory off)\n");
        }
    }
    wr64(WSMBUS_REG_CTRL, 0);
    wr64(WSMBUS_REG_IRQ_STATUS, 1);
    if (!mapBar1()) goto fail;

    if (OSBoolean *b = OSDynamicCast(OSBoolean, getProperty("WsmBusHID"))) fHidEnabled = b->isTrue();

    fCore = (struct wsmbus_guest *)IOMalloc(sizeof(struct wsmbus_guest));
    if (!fCore) goto fail;
    bzero(fCore, sizeof(struct wsmbus_guest));
    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) goto fail;
    fGate = IOCommandGate::commandGate(this);
    if (!fGate || fWorkLoop->addEventSource(fGate) != kIOReturnSuccess) goto fail;
    fTimer = IOTimerEventSource::timerEventSource(this, &WsmBusPCI::timerThunk);
    if (!fTimer || fWorkLoop->addEventSource(fTimer) != kIOReturnSuccess) goto fail;

    // A value that differs on every start (boot, kext reload): the host closes what an earlier guest instance held.
    epoch = (uint32_t)(mach_absolute_time() >> 10) | 1u;
    // closeGate()/openGate() are protected in IOEventSource: start the core through runAction like every other gated call.
    if (fGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &WsmBusPCI::gatedStartCore), &epoch) !=
        kIOReturnSuccess) {
        IOLog("WsmBusPCI: shared window too small (%llu bytes)\n", fShmSize);
        goto fail;
    }

    if (!setupInterrupt()) IOLog("WsmBusPCI: no interrupt; the bus runs on the 1 s timer only (high latency)\n");
    wr64(WSMBUS_REG_CTRL, WSMBUS_CTRL_ENABLE | WSMBUS_CTRL_IRQ_ENABLE);
    fGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &WsmBusPCI::serviceBusGated));
    fTimer->setTimeoutMS(kTimerMs);

    setProperty("WsmBusShmBytes", fShmSize, 64);
    setProperty("WsmBusInterrupt", fIntSrc ? (fIntIsMsi ? "MSI" : "INTx") : "none");
    setProperty("WsmBusGuestEpoch", epoch, 32);
    IOLog("WsmBusPCI: ready: %llu MiB window, interrupt %s, HID %s\n", fShmSize >> 20,
          fIntSrc ? (fIntIsMsi ? "MSI" : "INTx") : "none", fHidEnabled ? "on" : "off");
    registerService();
    return true;

fail:
    stop(provider);
    return false;
}

bool WsmBusPCI::mapBar1()
{
    static const struct { IOOptionBits opt; const char *name; } modes[] = {
        { kIOMapCopybackCache, "write-back" },
        { kIOMapWriteThruCache, "write-through" },
        { kIOMapWriteCombineCache, "write-combine" },
        { kIOMapInhibitCache, "uncached" },
    };
    static const uint8_t regs[] = { kIOPCIConfigBaseAddress1, kIOPCIConfigBaseAddress2 };
    uint64_t want = rd64(WSMBUS_REG_SHM_SIZE);
    if (want < (1u << 20)) {
        IOLog("WsmBusPCI: SHM_SIZE %llu too small\n", want);
        return false;
    }
    for (uint8_t reg : regs) {
        for (const auto &m : modes) {
            IOMemoryMap *map = fPci->mapDeviceMemoryWithRegister(reg, m.opt);
            if (!map) continue;
            if (map->getLength() < want) {
                map->release();
                break;
            }
            fBar1Map = map;
            fShm = (uint8_t *)map->getVirtualAddress();
            fShmSize = want;
            fBar1Cache = m.opt;
            fBar1Dev = fPci->getDeviceMemoryWithRegister(reg);
            if (fBar1Dev) fBar1Dev->retain();
            setProperty("WsmBusBar1Cache", m.name);
            return fBar1Dev != nullptr;
        }
    }
    IOLog("WsmBusPCI: cannot map BAR1\n");
    return false;
}

bool WsmBusPCI::setupInterrupt()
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
    if (idx < 0) idx = 0;
    fIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(this, &WsmBusPCI::actionThunk,
                                                                       &WsmBusPCI::filterThunk, fPci, idx);
    if (!fIntSrc) return false;
    if (fWorkLoop->addEventSource(fIntSrc) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fIntSrc);
        return false;
    }
    fIntSrc->enable();
    return true;
}

// Primary interrupt context: acknowledge, claim. INTx may be shared: only claim when our status bit is set.
bool WsmBusPCI::filterThunk(OSObject *owner, IOFilterInterruptEventSource *)
{
    WsmBusPCI *me = (WsmBusPCI *)owner;
    if (me->fStopped || !me->fRegs) return false;
    if (!me->fIntIsMsi && !(me->rd64(WSMBUS_REG_IRQ_STATUS) & 1)) return false;
    me->wr64(WSMBUS_REG_IRQ_STATUS, 1);
    return true;
}

void WsmBusPCI::actionThunk(OSObject *owner, IOInterruptEventSource *, int)
{
    WsmBusPCI *me = (WsmBusPCI *)owner;
    if (!me->fStopped) me->serviceBus();   // the work loop holds the gate for event-source actions
}

void WsmBusPCI::timerThunk(OSObject *owner, IOTimerEventSource *src)
{
    WsmBusPCI *me = (WsmBusPCI *)owner;
    if (me->fStopped) return;
    me->serviceBus();
    ++me->fTicks;
    for (uint32_t ch = 1; ch < WSMBUS_MAX_CHANNELS; ch++)
        if (me->fLinger[ch] && (int32_t)(me->fTicks - me->fLingerUntil[ch]) >= 0) me->endLinger(ch);   // process too slow
    if (me->fTicks % kPingEvery == 0 || me->fCore->clock_samples < 8) wsmbus_guest_ping(me->fCore);
    // Balloon watchdog: a daemon that stopped talking (hung, killed without clientDied yet) must not leave macOS short.
    // No owner but memory still held (a RECLAIM failed when the owner left): retry every 10 s.
    if (me->fBalloon && me->fBalloonCall && !me->fBalloonCallBusy && me->fBalloon->bytes()) {
        bool stale = me->fBalloonOwner && me->fTicks - me->fBalloonSeen > WSMBUS_BALLOON_WATCHDOG_S;
        bool orphan = !me->fBalloonOwner && me->fTicks % 10 == 0;
        if (stale || orphan) {
            if (stale) IOLog("WsmBusPCI: the memory daemon went quiet: giving macOS all of its memory back\n");
            me->fBalloonCallBusy = true;
            thread_call_enter(me->fBalloonCall);
        }
    }
    me->setProperty("WsmBusSession", me->fCore->session, 32);
    me->setProperty("WsmBusProtoErrors", me->fCore->proto_errors, 64);
    src->setTimeoutMS(kTimerMs);
}

// On the work loop. Unmap a lingering channel from its process, then let the host have the region back.
void WsmBusPCI::endLinger(uint32_t chan)
{
    if (!fLinger[chan]) return;
    fLinger[chan]->revoke(chan);
    fLinger[chan] = nullptr;
    if (fCoreStarted) wsmbus_guest_ack_close(fCore, chan);
}

IOReturn WsmBusPCI::gatedStartCore(void *a0, void *, void *, void *)
{
    if (wsmbus_guest_start(fCore, fShm, fShmSize, &kOps, this, *(uint32_t *)a0) != 0) return kIOReturnNoSpace;
    fCoreStarted = true;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::serviceBusGated(void *, void *, void *, void *)
{
    serviceBus();
    return kIOReturnSuccess;
}

void WsmBusPCI::serviceBus()
{
    if (!fCoreStarted || fStopped) return;
    for (int i = 0; i < 16; i++) {
        wsmbus_guest_service(fCore);
        if (wsmbus_guest_prepare_sleep(fCore)) break;   // nothing new: the host will interrupt us next time
    }
}

// ---- core callbacks (gate held) ----
void WsmBusPCI::coreDoorbell(void *ctx, uint32_t chan)
{
    WsmBusPCI *me = (WsmBusPCI *)ctx;
    if (me->fRegs && !me->fStopped) me->wr64(WSMBUS_REG_DOORBELL, chan);
}

uint64_t WsmBusPCI::coreNow(void *)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void WsmBusPCI::coreEvent(void *ctx, struct wsmbus_guest *, int kind, uint32_t chan, int32_t status)
{
    ((WsmBusPCI *)ctx)->onEvent(kind, chan, status);
}

bool WsmBusPCI::userClassAllowed(uint32_t cls)
{
    return cls == WSMBUS_CLASS_AUDIO_OUT || cls == WSMBUS_CLASS_AUDIO_IN || cls == WSMBUS_CLASS_CAMERA ||
           cls == WSMBUS_CLASS_STATUS || cls == WSMBUS_CLASS_WINDOW || cls == WSMBUS_CLASS_TEST;
}

void WsmBusPCI::onEvent(int kind, uint32_t chan, int32_t status)
{
    if (chan >= WSMBUS_MAX_CHANNELS) return;
    struct wsmbus_guest_dev *d = &fCore->dev[chan];
    switch (kind) {
    case WSMBUS_EV_DEV_ADDED:
        if (d->dev_class == WSMBUS_CLASS_HID && fHidEnabled) {
            fKernelOwned[chan] = true;
            if (wsmbus_guest_open(fCore, chan, 1, nullptr, 0) != 0) fKernelOwned[chan] = false;
        }
        break;
    case WSMBUS_EV_OPENED:
        if (fKernelOwned[chan]) {
            if (status == 0) createHid(chan);
            else fKernelOwned[chan] = false;
        }
        fGate->commandWakeup(d);   // a user client sleeping in ucOpen
        break;
    case WSMBUS_EV_CLOSED:
        if (fKernelOwned[chan]) {
            destroyHid(chan);
            fKernelOwned[chan] = false;
        }
        if (fOwner[chan]) {
            fOwner[chan]->fPending |= 1ull << chan;
            if (fCore->in_host_close) {
                // Keep the mapping until the process closes the channel (or kLingerTicks): the core holds the CLOSE_ACK,
                // so the host does not reuse the region meanwhile.
                fCore->defer_ack = 1;
                fLinger[chan] = fOwner[chan];
                fLingerUntil[chan] = fTicks + kLingerTicks;
            } else {
                // Session lost / device replaced: there is no ACK to hold back; unmap now.
                fOwner[chan]->revoke(chan);
            }
            fOwner[chan] = nullptr;
            fGate->commandWakeup(&fOwner[0]);
        }
        fGate->commandWakeup(d);
        break;
    case WSMBUS_EV_DATA:
        if (fKernelOwned[chan]) drainHid(chan);
        else if (fOwner[chan]) {
            fOwner[chan]->fPending |= 1ull << chan;
            fGate->commandWakeup(&fOwner[0]);
        }
        break;
    case WSMBUS_EV_SESSION_UP:
    case WSMBUS_EV_SESSION_DOWN:
        setProperty("WsmBusSession", kind == WSMBUS_EV_SESSION_UP ? 2u : 0u, 32);
        fGate->commandWakeup(&fOwner[0]);
        break;
    default:
        break;
    }
}

// ---- HID ----
void WsmBusPCI::createHid(uint32_t chan)
{
    struct wsmbus_guest_dev *d = &fCore->dev[chan];
    struct wsmbus_hid_desc hd;
    if (fHid[chan] || d->desc_len < sizeof(hd)) goto bad;
    memcpy(&hd, d->desc, sizeof(hd));
    if (hd.version < 1 || hd.report_desc_len == 0 || hd.report_desc_len > WSMBUS_HID_REPORT_DESC_MAX ||
        hd.report_desc_len > d->desc_len - sizeof(hd) || hd.max_input_report > WSMBUS_HID_REPORT_MAX)
        goto bad;
    {
        WsmBusHIDDevice *nub = OSTypeAlloc(WsmBusHIDDevice);
        if (!nub || !nub->initWith(this, chan, &hd, d->desc + sizeof(hd), d->name)) {
            OSSafeReleaseNULL(nub);
            goto bad;
        }
        if (!nub->attach(this)) {
            nub->release();
            goto bad;
        }
        if (!nub->start(this)) {
            nub->detach(this);
            nub->release();
            goto bad;
        }
        fHid[chan] = nub;
        IOLog("WsmBusPCI: HID device \"%s\" on channel %u\n", d->name, chan);
        return;
    }
bad:
    IOLog("WsmBusPCI: channel %u: unusable HID descriptor, closing\n", chan);
    wsmbus_guest_close(fCore, chan, WSMBUS_CLOSE_PROTOCOL);
}

void WsmBusPCI::destroyHid(uint32_t chan)
{
    WsmBusHIDDevice *nub = fHid[chan];
    if (!nub) return;
    fHid[chan] = nullptr;
    nub->detachFromBus();
    nub->terminate();
    nub->release();
}

void WsmBusPCI::drainHid(uint32_t chan)
{
    struct wsmbus_ring_view rx, tx;
    WsmBusHIDDevice *nub = fHid[chan];
    if (!nub || wsmbus_guest_rings(fCore, chan, &rx, &tx) != 0) return;
    for (int n = 0; n < 256; n++) {
        struct wsmbus_frame f;
        const uint8_t *p;
        int rc = wsmbus_ring_peek(&rx, &f, &p);
        if (rc == 0) break;
        if (rc < 0) {
            wsmbus_guest_close(fCore, chan, WSMBUS_CLOSE_PROTOCOL);
            return;
        }
        if (f.type == WSMBUS_HID_INPUT && f.len > 0 && f.len <= WSMBUS_HID_REPORT_MAX) {
            uint8_t report[WSMBUS_HID_REPORT_MAX];
            uint64_t now = coreNow(nullptr), when = now;
            memcpy(report, p, f.len);
            if (fCore->clock_rtt_ns) {   // keep the Windows event time (clock-mapped), never in the future
                uint64_t local = wsmbus_guest_host_to_local(fCore, f.ts_ns);
                if (local <= now && now - local < 1000000000ull) when = local;
            }
            wsmbus_ring_consume(&rx);
            nub->deliverInput(report, f.len, when);
            continue;
        }
        wsmbus_ring_consume(&rx);
    }
}

IOReturn WsmBusPCI::hidOutput(uint32_t chan, const void *report, uint32_t len)
{
    GateArgs a = {};
    a.chan = chan;
    a.params = report;
    a.plen = len;
    return fGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &WsmBusPCI::gatedHidOutput), &a);
}

IOReturn WsmBusPCI::gatedHidOutput(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    struct wsmbus_ring_view rx, tx;
    if (fStopped || !fKernelOwned[a->chan] || a->plen > WSMBUS_HID_REPORT_MAX) return kIOReturnNotReady;
    if (wsmbus_guest_rings(fCore, a->chan, &rx, &tx) != 0) return kIOReturnNotReady;
    if (wsmbus_ring_write(&tx, WSMBUS_HID_OUTPUT, 0, 0, coreNow(nullptr), a->params, a->plen) != 0) return kIOReturnNoSpace;
    wsmbus_guest_notify(fCore, a->chan);
    return kIOReturnSuccess;
}

// ---- user clients ----
IOReturn WsmBusPCI::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *, IOUserClient **handler)
{
    if (type != WSMBUS_UC_TYPE || fStopped) return kIOReturnBadArgument;
    WsmBusUserClient *c = OSTypeAlloc(WsmBusUserClient);
    if (!c) return kIOReturnNoMemory;
    if (!c->initWithTask(owningTask, securityID, type) || !c->attach(this)) {
        c->release();
        return kIOReturnError;
    }
    if (!c->start(this)) {
        c->detach(this);
        c->release();
        return kIOReturnError;
    }
    *handler = c;
    return kIOReturnSuccess;
}

#define GATED(fn) fGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &WsmBusPCI::fn), &a)

// ---- balloon (docs/adaptive-memory.md) ----
void WsmBusPCI::balloonCallThunk(thread_call_param_t p0, thread_call_param_t)
{
    WsmBusPCI *me = (WsmBusPCI *)p0;
    if (me->fBalloon && !me->fStopped) me->fBalloon->releaseAll();
    me->fBalloonCallBusy = false;
}

IOReturn WsmBusPCI::gatedBalloonOwner(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    if (fStopped) return kIOReturnNotReady;
    if (fBalloonOwner && fBalloonOwner != a->c) return kIOReturnBusy;
    fBalloonOwner = a->c;
    fBalloonSeen = fTicks;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucBalloon(WsmBusUserClient *c, uint64_t target, uint64_t maxStep, uint64_t out[5])
{
    GateArgs a = {};
    if (!c->fAdmin) return kIOReturnNotPrivileged;
    if (!fBalloon) return kIOReturnUnsupported;
    a.c = c;
    IOReturn r = GATED(gatedBalloonOwner);
    if (r != kIOReturnSuccess) return r;
    // Outside the gate: inflating may wait for macOS to free memory, and the bus (audio, input) must keep running.
    r = fBalloon->adjust(target, maxStep, out);
    setProperty("WsmBusBalloonBytes", out[0], 64);
    setProperty("WsmBusBalloonReleased", out[1], 64);
    return r;
}

IOReturn WsmBusPCI::ucFreeHint(WsmBusUserClient *c, uint64_t maxBytes, uint64_t out[2])
{
    GateArgs a = {};
    if (!c->fAdmin) return kIOReturnNotPrivileged;
    if (!fBalloon) return kIOReturnUnsupported;
    a.c = c;
    IOReturn r = GATED(gatedBalloonOwner);   // the balloon's owner only (wsm-memd)
    if (r != kIOReturnSuccess) return r;
    // Outside the gate, like the balloon: taking the pages may wait for macOS.
    r = fBalloon->hint(maxBytes, out);
    if (r == kIOReturnSuccess) setProperty("WsmBusBalloonHinted", out[1], 64);
    return r;
}

IOReturn WsmBusPCI::ucMemReport(WsmBusUserClient *c, const struct wsmbus_mem_guest *in, struct wsmbus_mem_host *out)
{
    GateArgs a = {};
    if (!c->fAdmin) return kIOReturnNotPrivileged;
    a.c = c;
    a.params = in;
    a.out = out;
    return GATED(gatedMemReport);
}
IOReturn WsmBusPCI::gatedMemReport(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    const struct wsmbus_mem_guest *in = (const struct wsmbus_mem_guest *)a->params;
    struct wsmbus_mem_host *out = (struct wsmbus_mem_host *)a->out;
    if (fStopped || !fShm) return kIOReturnNotReady;
    if (a->c == fBalloonOwner) fBalloonSeen = fTicks;

    // guest block: seqlock write (odd while writing). The kernel's own numbers replace the daemon's where it has them.
    volatile struct wsmbus_mem_guest *g = (volatile struct wsmbus_mem_guest *)(fShm + WSMBUS_MEMINFO_OFF);
    uint32_t seq = g->seq & ~1u;
    g->seq = seq + 1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    struct wsmbus_mem_guest tmp = *in;
    tmp.magic = WSMBUS_MEM_GUEST_MAGIC;
    tmp.seq = seq + 1;
    tmp.flags &= WSMBUS_MEMF_ACTIVE;
    if (fBalloon) {
        tmp.balloon_mib = (uint32_t)(fBalloon->bytes() >> 20);
        tmp.released_mib = (uint32_t)(fBalloon->releasedBytes() >> 20);
        if (fBalloon->caps() & WSMBUS_BAL_CAP_RELEASE) tmp.flags |= WSMBUS_MEMF_RELEASES;
    } else {
        tmp.balloon_mib = tmp.released_mib = 0;
    }
    tmp.reason[sizeof(tmp.reason) - 1] = 0;
    tmp.update_ns = coreNow(nullptr);
    bcopy(&tmp, (void *)g, sizeof(tmp));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    g->seq = seq + 2;

    // host block: seqlock read
    const volatile struct wsmbus_mem_host *h =
        (const volatile struct wsmbus_mem_host *)(fShm + WSMBUS_MEMINFO_OFF + sizeof(struct wsmbus_mem_guest));
    bzero(out, sizeof(*out));
    for (int tries = 0; tries < 8; tries++) {
        uint32_t s1 = h->seq;
        if (s1 & 1) continue;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        bcopy((const void *)h, out, sizeof(*out));
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (h->seq == s1) break;
        bzero(out, sizeof(*out));
    }
    if (out->magic != WSMBUS_MEM_HOST_MAGIC) bzero(out, sizeof(*out));
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucGetInfo(uint64_t out[6])
{
    GateArgs a = {};
    a.o = out;
    return GATED(gatedInfo);
}
IOReturn WsmBusPCI::gatedInfo(void *arg, void *, void *, void *)
{
    uint64_t *o = ((GateArgs *)arg)->o, mask = 0;
    for (uint32_t c = 1; c < WSMBUS_MAX_CHANNELS; c++) if (fCore->dev[c].present) mask |= 1ull << c;
    o[0] = WSMBUS_UC_VERSION;
    o[1] = (uint64_t)fCore->session;
    o[2] = fCore->host_epoch;
    o[3] = fCore->guest_epoch;
    o[4] = fCore->proto_errors;
    o[5] = mask;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucGetDevice(WsmBusUserClient *c, uint32_t chan, struct wsmbus_uc_device *out)
{
    GateArgs a = {};
    a.c = c;
    a.chan = chan;
    a.out = out;
    return GATED(gatedDevice);
}
IOReturn WsmBusPCI::gatedDevice(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    struct wsmbus_uc_device *o = (struct wsmbus_uc_device *)a->out;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS || !fCore->dev[a->chan].present) return kIOReturnNotFound;
    struct wsmbus_guest_dev *d = &fCore->dev[a->chan];
    bzero(o, sizeof(*o));
    o->chan = a->chan;
    o->gen = d->gen;
    o->dev_class = d->dev_class;
    o->dev_id = d->dev_id;
    o->flags = d->flags;
    o->open_state = d->open_state;
    o->mine = fOwner[a->chan] == a->c;
    o->desc_len = d->desc_len;
    memcpy(o->name, d->name, sizeof(o->name));
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucGetDesc(uint32_t chan, void *out, uint32_t *len)
{
    GateArgs a = {};
    a.chan = chan;
    a.out = out;
    a.len = len;
    return GATED(gatedDesc);
}
IOReturn WsmBusPCI::gatedDesc(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS || !fCore->dev[a->chan].present) return kIOReturnNotFound;
    struct wsmbus_guest_dev *d = &fCore->dev[a->chan];
    uint32_t n = d->desc_len < *a->len ? d->desc_len : *a->len;
    memcpy(a->out, d->desc, n);
    *a->len = n;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucOpen(WsmBusUserClient *c, uint32_t chan, uint32_t gen, uint32_t cls, const void *params, uint32_t plen,
                           int32_t *status)
{
    GateArgs a = {};
    a.c = c;
    a.chan = chan;
    a.gen = gen;
    a.cls = cls;
    a.params = params;
    a.plen = plen;
    a.status = status;
    return GATED(gatedOpen);
}
IOReturn WsmBusPCI::gatedOpen(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    AbsoluteTime deadline;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS || !fCore->dev[a->chan].present) return kIOReturnNotFound;
    struct wsmbus_guest_dev *d = &fCore->dev[a->chan];
    if (d->gen != a->gen || d->dev_class != a->cls) return kIOReturnNotFound;   // stale handle or wrong device
    if (!userClassAllowed(d->dev_class)) return kIOReturnNotPermitted;
    if ((d->flags & WSMBUS_CHF_GUEST_ROOT_ONLY) && !a->c->fAdmin) return kIOReturnNotPrivileged;
    if (fOwner[a->chan] || d->open_state != WSMBUS_OS_CLOSED) return kIOReturnBusy;
    int rc = wsmbus_guest_open(fCore, a->chan, (uint64_t)(uintptr_t)a->c, a->params, a->plen);
    if (rc != 0) return rc == WSMBUS_E_AGAIN ? kIOReturnNotReady : kIOReturnError;
    fOwner[a->chan] = a->c;
    clock_interval_to_deadline(kOpenTimeoutMs, kMillisecondScale, &deadline);
    while (d->open_state == WSMBUS_OS_OPENING && !fStopped) {
        if (fGate->commandSleep(d, deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
    }
    if (d->open_state == WSMBUS_OS_OPEN) {
        *a->status = 0;
        return kIOReturnSuccess;
    }
    if (d->open_state == WSMBUS_OS_OPENING) {   // no answer: give up (the host will see our CLOSE)
        wsmbus_guest_close(fCore, a->chan, WSMBUS_CLOSE_NORMAL);
        *a->status = WSMBUS_E_IO;
    } else {
        *a->status = d->last_status ? d->last_status : WSMBUS_E_IO;
    }
    fOwner[a->chan] = nullptr;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucClose(WsmBusUserClient *c, uint32_t chan)
{
    GateArgs a = {};
    a.c = c;
    a.chan = chan;
    return GATED(gatedClose);
}
IOReturn WsmBusPCI::gatedClose(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS) return kIOReturnNotOpen;
    if (fLinger[a->chan] == a->c) {   // the host closed it first: the process has now let go
        endLinger(a->chan);
        return kIOReturnSuccess;
    }
    if (fOwner[a->chan] != a->c) return kIOReturnNotOpen;
    a->c->revoke(a->chan);
    wsmbus_guest_close(fCore, a->chan, WSMBUS_CLOSE_NORMAL);
    fOwner[a->chan] = nullptr;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucMap(WsmBusUserClient *c, uint32_t chan, task_t task, uint64_t out[4])
{
    GateArgs a = {};
    a.c = c;
    a.chan = chan;
    a.task = task;
    a.o = out;
    return GATED(gatedMap);
}
IOReturn WsmBusPCI::gatedMap(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    uint64_t off;
    uint32_t size;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS || fOwner[a->chan] != a->c) return kIOReturnNotOpen;
    if (wsmbus_guest_region(fCore, a->chan, &off, &size) != 0) return kIOReturnNotOpen;
    if (a->c->fMaps[a->chan]) {
        a->o[0] = a->c->fMaps[a->chan]->getAddress();
    } else {
        // Only this channel's pages: the process cannot see other channels (or the control ring).
        IODeviceMemory *sub = IODeviceMemory::withSubRange(fBar1Dev, off, size);
        if (!sub) return kIOReturnNoMemory;
        IOMemoryMap *map = sub->createMappingInTask(a->task, 0, kIOMapAnywhere | fBar1Cache);
        sub->release();
        if (!map) return kIOReturnVMError;
        a->c->fMaps[a->chan] = map;
        a->o[0] = map->getAddress();
    }
    const struct wsmbus_chan_desc *t = (const struct wsmbus_chan_desc *)(fShm + WSMBUS_TABLE_OFF) + a->chan;
    a->o[1] = size;
    a->o[2] = t->h2g_size;
    a->o[3] = t->g2h_size;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucNotify(WsmBusUserClient *c, uint32_t chan)
{
    GateArgs a = {};
    a.c = c;
    a.chan = chan;
    return GATED(gatedNotify);
}
IOReturn WsmBusPCI::gatedNotify(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    if (a->chan == 0 || a->chan >= WSMBUS_MAX_CHANNELS || fOwner[a->chan] != a->c) return kIOReturnNotOpen;
    wsmbus_guest_notify(fCore, a->chan);
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucWait(WsmBusUserClient *c, uint64_t mask, uint32_t timeout_ms, uint64_t *got)
{
    GateArgs a = {};
    a.c = c;
    a.mask = mask;
    a.timeout = timeout_ms > 10000 ? 10000 : timeout_ms;
    a.o = got;
    return GATED(gatedWait);
}
IOReturn WsmBusPCI::gatedWait(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    AbsoluteTime deadline;
    clock_interval_to_deadline(a->timeout, kMillisecondScale, &deadline);
    while (!(a->c->fPending & a->mask) && !fStopped && !a->c->fClosing) {
        if (fGate->commandSleep(&fOwner[0], deadline, THREAD_ABORTSAFE) != THREAD_AWAKENED) break;
    }
    *a->o = a->c->fPending & a->mask;
    a->c->fPending &= ~a->mask;
    return kIOReturnSuccess;
}

IOReturn WsmBusPCI::ucClock(uint64_t out[3])
{
    GateArgs a = {};
    a.o = out;
    return GATED(gatedClock);
}
IOReturn WsmBusPCI::gatedClock(void *arg, void *, void *, void *)
{
    uint64_t *o = ((GateArgs *)arg)->o;
    o[0] = (uint64_t)fCore->clock_offset_ns;
    o[1] = fCore->clock_rtt_ns;
    o[2] = fCore->clock_samples;
    return kIOReturnSuccess;
}

void WsmBusPCI::ucGone(WsmBusUserClient *c)
{
    GateArgs a = {};
    a.c = c;
    GATED(gatedGone);
    // The balloon owner left (wsm-memd stopped, crashed or was updated): macOS gets all of its memory back now, and the
    // next daemon starts from there. Outside the gate (it may take a moment).
    if (a.out && fBalloon) fBalloon->releaseAll();
}
IOReturn WsmBusPCI::gatedGone(void *arg, void *, void *, void *)
{
    GateArgs *a = (GateArgs *)arg;
    for (uint32_t ch = 1; ch < WSMBUS_MAX_CHANNELS; ch++) {
        if (fLinger[ch] == a->c) endLinger(ch);
        if (fOwner[ch] != a->c) continue;
        a->c->revoke(ch);
        wsmbus_guest_close(fCore, ch, WSMBUS_CLOSE_CLIENT_DIED);
        fOwner[ch] = nullptr;
    }
    if (fBalloonOwner == a->c) {
        fBalloonOwner = nullptr;
        a->out = (void *)1;   // tell ucGone to deflate
    }
    fGate->commandWakeup(&fOwner[0]);
    return kIOReturnSuccess;
}

// ---- teardown ----
IOReturn WsmBusPCI::gatedStop(void *, void *, void *, void *)
{
    for (uint32_t ch = 1; ch < WSMBUS_MAX_CHANNELS; ch++) {
        destroyHid(ch);
        if (fLinger[ch]) endLinger(ch);
        if (fOwner[ch]) {
            fOwner[ch]->revoke(ch);
            fOwner[ch] = nullptr;
        }
    }
    if (fCoreStarted) {
        wsmbus_guest_stop(fCore);
        fCoreStarted = false;
    }
    fGate->commandWakeup(&fOwner[0]);
    for (uint32_t ch = 0; ch < WSMBUS_MAX_CHANNELS; ch++) fGate->commandWakeup(&fCore->dev[ch]);
    return kIOReturnSuccess;
}

void WsmBusPCI::stop(IOService *provider)
{
    fStopped = true;
    if (fTimer) fTimer->cancelTimeout();
    if (fIntSrc) fIntSrc->disable();
    if (fGate && fCore) fGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &WsmBusPCI::gatedStop));
    if (fBalloonCall) {
        thread_call_cancel(fBalloonCall);
        while (fBalloonCallBusy) IOSleep(10);   // a running give-back finishes first (it checks fStopped)
    }
    if (fBalloon) {
        fBalloon->releaseAll();                 // while BAR0 is still mapped
        OSSafeReleaseNULL(fBalloon);
    }
    if (fBalloonCall) {
        thread_call_free(fBalloonCall);
        fBalloonCall = nullptr;
    }
    if (fRegs) {
        wr64(WSMBUS_REG_CTRL, 0);
        wr64(WSMBUS_REG_IRQ_STATUS, 1);
    }
    teardown();
    if (fOpened) {
        fPci->close(this);
        fOpened = false;
    }
    super::stop(provider);
}

void WsmBusPCI::teardown()
{
    if (fWorkLoop) {
        if (fIntSrc) fWorkLoop->removeEventSource(fIntSrc);
        if (fTimer) fWorkLoop->removeEventSource(fTimer);
        if (fGate) fWorkLoop->removeEventSource(fGate);
    }
    OSSafeReleaseNULL(fIntSrc);
    OSSafeReleaseNULL(fTimer);
    OSSafeReleaseNULL(fGate);
    OSSafeReleaseNULL(fWorkLoop);
    fShm = nullptr;
    fRegs = nullptr;
    OSSafeReleaseNULL(fBar1Map);
    OSSafeReleaseNULL(fBar1Dev);
    OSSafeReleaseNULL(fBar0Map);
}

void WsmBusPCI::free()
{
    teardown();
    if (fCore) {
        IOFree(fCore, sizeof(struct wsmbus_guest));
        fCore = nullptr;
    }
    OSSafeReleaseNULL(fPci);
    super::free();
}
