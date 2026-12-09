// WsmFsPCI.cpp - IOKit PCI driver for QEMU's "wsm-fs-pci" (vendor 0x1234, device 0x5747), see wsm_fs_proto.h.
//
// start():  open the provider, enable memory decoding + bus mastering, map BAR0 uncached and check the ID register,
//           validate NSLOTS / SLOT_SIZE / SLOT_BASE, map BAR1 (write-back first, then write-through, write-combine,
//           uncached; the mode used is published as IORegistry property "WsmFsBar1Cache"), reset every slot header to
//           FREE, create the wsmfs_chan, install the completion interrupt (MSI if the provider offers it, else INTx),
//           write CTRL = ENABLE | IRQ_ON_COMPLETE [| HOST_POLL] and publish the channel for "wsmfs" mounts.
// stop():   disable the interrupt, CTRL = 0, kill the channel (every waiter gets ENXIO). The BAR mappings and this
//           object stay alive until the channel's last reference (a mount) is dropped: opDestroy() releases them.
// Tunables (personality properties, read at start): WsmFsHostPoll (bool), WsmFsSpinUs (number). Runtime: sysctl vfs.wsmfs.*
#include "WsmFsPCI.hpp"
#include <libkern/libkern.h>

#define super IOService
OSDefineMetaClassAndStructors(WsmFsPCI, IOService)

namespace {
constexpr uint32_t kIdMagic = 0x44534657u;   // 'WFSD'
constexpr uint32_t kIdVersion = 1;
}

bool WsmFsPCI::start(IOService *provider)
{
    uint8_t *bases[WSMFS_NSLOTS];
    uint64_t id, nslots, slotSize, slotBase;
    static const wsmfs_chan_ops ops = { &WsmFsPCI::opKick, &WsmFsPCI::opReadEpoch, &WsmFsPCI::opSetHostPoll,
                                        &WsmFsPCI::opDestroy };
    int err;

    if (!super::start(provider)) return false;
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;
    fPci->retain();

    if (!fPci->open(this)) {
        IOLog("WsmFsPCI: provider open failed\n");
        goto fail;
    }
    fOpened = true;
    fPci->setMemoryEnable(true);
    fPci->setBusLeadEnable(true);

    fBar0Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
    if (!fBar0Map || fBar0Map->getLength() < 0x50) {
        IOLog("WsmFsPCI: cannot map BAR0\n");
        goto fail;
    }
    fRegs = (volatile uint8_t *)fBar0Map->getVirtualAddress();
    id = rd64(WSMFS_REG_ID);
    if ((uint32_t)id != kIdMagic || (uint32_t)(id >> 32) != kIdVersion) {
        IOLog("WsmFsPCI: bad ID register 0x%016llx (want version %u of 'WFSD')\n", id, kIdVersion);
        goto fail;
    }
    wr64(WSMFS_REG_CTRL, 0);
    wr64(WSMFS_REG_IRQ_STATUS, 1);

    nslots = rd64(WSMFS_REG_NSLOTS);
    slotSize = rd64(WSMFS_REG_SLOT_SIZE);
    slotBase = rd64(WSMFS_REG_SLOT_BASE);
    if (nslots == 0 || slotSize != WSMFS_SLOT_SIZE || slotBase < 4096 || (slotBase & 4095)) {
        IOLog("WsmFsPCI: unsupported geometry nslots=%llu slot_size=%llu (want %u) slot_base=%llu\n", nslots, slotSize,
              WSMFS_SLOT_SIZE, slotBase);
        goto fail;
    }
    if (nslots > WSMFS_NSLOTS) nslots = WSMFS_NSLOTS;   // the client uses at most 32
    if (!mapBar1()) goto fail;
    if (fBar1Map->getLength() < slotBase + nslots * slotSize) {
        IOLog("WsmFsPCI: BAR1 too small (%llu bytes) for %llu slots\n", (unsigned long long)fBar1Map->getLength(), nslots);
        goto fail;
    }
    fNslots = (uint32_t)nslots;
    for (uint32_t i = 0; i < fNslots; i++) bases[i] = fBar1 + slotBase + (uint64_t)i * slotSize;

    if (OSBoolean *b = OSDynamicCast(OSBoolean, getProperty("WsmFsHostPoll"))) wsmfs_host_poll = b->isTrue() ? 1 : 0;
    if (OSNumber *n = OSDynamicCast(OSNumber, getProperty("WsmFsSpinUs"))) wsmfs_spin_us = (int)n->unsigned32BitValue();

    retain();   // owned by the channel; released in opDestroy()
    err = wsmfs_chan_create(fNslots, bases, &ops, this, "wsm-fs-pci", &fChan);
    if (err) {
        release();
        IOLog("WsmFsPCI: wsmfs_chan_create failed: %d\n", err);
        goto fail;
    }
    wsmfs_chan_set_ring(fChan, fBar1 + WSMFS_NOTIFY_OFF);   // invalidation ring (host -> guest), see wsm_fs_proto.h
    if (!setupInterrupt()) {
        IOLog("WsmFsPCI: interrupt setup failed; requests will complete by polling (10 ms granularity)\n");
        teardownInterrupt();
    }
    writeCtrl();
    wsmfs_chan_publish(fChan);

    setProperty("WsmFsBar1Cache", fBar1Mode);
    setProperty("WsmFsSlots", fNslots, 32);
    setProperty("WsmFsInterrupt", fIntSrc ? (fIntIsMsi ? "MSI" : "INTx") : "none");
    setProperty("WsmFsEpoch", rd64(WSMFS_REG_EPOCH), 64);
    IOLog("WsmFsPCI: ready: %u slots, BAR1 %s, interrupt %s (index %d), host_poll %d, spin %d us\n", fNslots, fBar1Mode,
          fIntSrc ? (fIntIsMsi ? "MSI" : "INTx") : "none", fIntIndex, wsmfs_host_poll, wsmfs_spin_us);
    registerService();
    return true;

fail:
    stop(provider);
    return false;
}

bool WsmFsPCI::mapBar1()
{
    static const struct { IOOptionBits opt; const char *name; } modes[] = {
        { kIOMapCopybackCache, "write-back" },
        { kIOMapWriteThruCache, "write-through" },
        { kIOMapWriteCombineCache, "write-combine" },
        { kIOMapInhibitCache, "uncached" },
    };
    // BAR1 is a 64-bit BAR at config 0x14; if BAR0 were 64-bit it would be the next register pair (0x18).
    static const uint8_t regs[] = { kIOPCIConfigBaseAddress1, kIOPCIConfigBaseAddress2 };
    for (uint8_t reg : regs) {
        for (const auto &m : modes) {
            IOMemoryMap *map = fPci->mapDeviceMemoryWithRegister(reg, m.opt);
            if (!map) continue;
            if (map->getLength() < (64u << 20)) {   // the slot window is 128 MiB; anything small is the wrong BAR
                map->release();
                break;
            }
            fBar1Map = map;
            fBar1 = (uint8_t *)map->getVirtualAddress();
            fBar1Mode = m.name;
            return true;
        }
    }
    IOLog("WsmFsPCI: cannot map BAR1 (slot window) in any cache mode\n");
    return false;
}

void WsmFsPCI::writeCtrl()
{
    uint64_t v = WSMFS_CTRL_ENABLE | WSMFS_CTRL_IRQ_ON_COMPLETE | WSMFS_CTRL_IRQ_IF_WANTED | (wsmfs_host_poll ? WSMFS_CTRL_HOST_POLL : 0);
    if (fRegs) wr64(WSMFS_REG_CTRL, v);
}

bool WsmFsPCI::setupInterrupt()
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
    if (idx < 0) idx = 0;   // legacy INTx
    fIntIndex = idx;

    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) return false;
    fIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(this, &WsmFsPCI::actionThunk,
                                                                       &WsmFsPCI::filterThunk, fPci, idx);
    if (!fIntSrc) return false;
    if (fWorkLoop->addEventSource(fIntSrc) != kIOReturnSuccess) {
        fIntSrc->release();
        fIntSrc = nullptr;
        return false;
    }
    fIntSrc->enable();
    return true;
}

void WsmFsPCI::teardownInterrupt()
{
    if (fIntSrc) {
        fIntSrc->disable();
        if (fWorkLoop) fWorkLoop->removeEventSource(fIntSrc);
        fIntSrc->release();
        fIntSrc = nullptr;
    }
    OSSafeReleaseNULL(fWorkLoop);
}

// Primary interrupt context: no locks, no allocation. INTx is level-triggered and may be shared: claim it only if our
// IRQ_STATUS bit is set, and deassert it here. MSI is acknowledged in the action (thread) before scanning.
bool WsmFsPCI::filterThunk(OSObject *owner, IOFilterInterruptEventSource *)
{
    WsmFsPCI *me = (WsmFsPCI *)owner;
    if (me->fStopped || !me->fRegs) return false;
    if (!me->fIntIsMsi) {
        if (!(me->rd64(WSMFS_REG_IRQ_STATUS) & 1)) return false;   // shared line, not ours
    }
    // Acknowledge first (a completion after this raises a new interrupt), then wake the DONE waiters right here:
    // no work-loop hop, no mutex (thread_wakeup is interrupt-safe). The action only runs to reap orphaned slots.
    me->wr64(WSMFS_REG_IRQ_STATUS, 1);
    if (!me->fChan) return false;
    return wsmfs_chan_irq_filter(me->fChan) != 0;
}

// Work-loop thread: acknowledge first (a completion after this raises a new interrupt), then wake the waiters.
void WsmFsPCI::actionThunk(OSObject *owner, IOInterruptEventSource *, int)
{
    WsmFsPCI *me = (WsmFsPCI *)owner;
    if (me->fStopped || !me->fChan) return;
    wsmfs_chan_complete(me->fChan);   // reap orphans (thread context)
}

void WsmFsPCI::opKick(void *ctx)
{
    WsmFsPCI *me = (WsmFsPCI *)ctx;
    if (!wsmfs_host_poll && me->fRegs) me->wr64(WSMFS_REG_DOORBELL, 1);
}

uint64_t WsmFsPCI::opReadEpoch(void *ctx)
{
    WsmFsPCI *me = (WsmFsPCI *)ctx;
    return me->fRegs ? me->rd64(WSMFS_REG_EPOCH) : 0;
}

void WsmFsPCI::opSetHostPoll(void *ctx, int on)
{
    WsmFsPCI *me = (WsmFsPCI *)ctx;
    if (me->fStopped) return;
    wsmfs_host_poll = on ? 1 : 0;
    me->writeCtrl();
    if (!on) me->wr64(WSMFS_REG_DOORBELL, 1);   // pick up anything submitted while switching
}

// Last channel reference gone (device stopped and no mount left): now the mappings can go.
void WsmFsPCI::opDestroy(void *ctx)
{
    WsmFsPCI *me = (WsmFsPCI *)ctx;
    me->releaseMappings();
    me->release();
}

void WsmFsPCI::releaseMappings()
{
    fRegs = nullptr;
    fBar1 = nullptr;
    OSSafeReleaseNULL(fBar1Map);
    OSSafeReleaseNULL(fBar0Map);
}

void WsmFsPCI::stop(IOService *provider)
{
    fStopped = true;
    teardownInterrupt();
    if (fRegs) {
        wr64(WSMFS_REG_CTRL, 0);
        wr64(WSMFS_REG_IRQ_STATUS, 1);
    }
    if (fChan) {
        struct wsmfs_chan *ch = fChan;
        wsmfs_chan_kill(ch);
        // fChan stays readable for a racing action routine only until here; the interrupt source is gone already.
        fChan = nullptr;
        wsmfs_chan_unref(ch);   // may call opDestroy() -> releaseMappings() + release()
    } else {
        releaseMappings();
    }
    if (fOpened) {
        fPci->close(this);
        fOpened = false;
    }
    super::stop(provider);
}

void WsmFsPCI::free()
{
    releaseMappings();
    OSSafeReleaseNULL(fPci);
    super::free();
}
