// WsmFsRevUserClient.cpp - the reverse-channel user client (ABI: wsm_fs_uc.h). Small and defensive:
//
// - Root only (initWithTask: kIOClientPrivilegeAdministrator). One client at a time: WsmFsPCI::newUserClient claims
//   the slot (atomic owner pointer) before start(); a second open gets kIOReturnExclusiveAccess.
// - Every register write goes through WsmFsPCI::rev*() under its fRevLock, which re-checks that this client still owns
//   the slot and that the provider has not stopped. No method touches a register or a BAR mapping by itself.
// - Memory: only BAR1 [WSMFS_REV_OFF, WSMFS_REV_OFF + WSMFS_REV_SIZE) can be mapped (WsmFsPCI::revCopyMemory).
// - WAIT never loses a wake-up: assert_wait_deadline() on the generation's address first, then re-read the
//   generation (and the closing/stopped flags); if anything changed, cancel our own wait with thread_wakeup() before
//   thread_block(). The interrupt filter increments the generation before it calls thread_wakeup() on that address.
// - Close / death / provider termination: RCTRL = 0, slot freed, any blocked WAIT woken (kIOReturnAborted on close,
//   kIOReturnNotAttached when the device went away).
#include "WsmFsRevUserClient.hpp"
#include <kern/clock.h>
#include <kern/sched_prim.h>

#define super IOUserClient
OSDefineMetaClassAndStructors(WsmFsRevUserClient, IOUserClient)

// Argument counts and sizes are checked by IOUserClient::externalMethod against this table before any handler runs
// (exact scalar counts, no structures); the handlers check them again.
const IOExternalMethodDispatch WsmFsRevUserClient::sMethods[WSMFS_UC_NUM_METHODS] = {
    // function,                   scalar in,          struct in, scalar out,        struct out
    { &WsmFsRevUserClient::sInfo,   0,                  0,         WSMFS_UC_INFO_OUT, 0 },   // WSMFS_UC_INFO
    { &WsmFsRevUserClient::sWait,   WSMFS_UC_WAIT_IN,   0,         WSMFS_UC_WAIT_OUT, 0 },   // WSMFS_UC_WAIT
    { &WsmFsRevUserClient::sKick,   0,                  0,         0,                 0 },   // WSMFS_UC_KICK
    { &WsmFsRevUserClient::sEnable, WSMFS_UC_ENABLE_IN, 0,         0,                 0 },   // WSMFS_UC_ENABLE
};

bool WsmFsRevUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if (!super::initWithTask(owningTask, securityID, type, properties)) return false;
    if (type != WSMFS_UC_TYPE_REV) return false;
    // Root only (no log line: an unprivileged process could otherwise fill the log).
    return clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
}

bool WsmFsRevUserClient::start(IOService *provider)
{
    WsmFsPCI *p;
    if (!super::start(provider)) return false;
    p = OSDynamicCast(WsmFsPCI, provider);
    // Only WsmFsPCI::newUserClient creates us, and it claims the slot for us before calling start().
    if (!p || !p->revIsOwner(this) || p->revStopped()) return false;
    p->retain();
    fProv = p;
    return true;
}

// The provider is terminating (or we are, after clientClose): wake a blocked WAIT and drop RCTRL right away instead
// of waiting for stop(), which IOKit may defer until in-flight calls return.
bool WsmFsRevUserClient::willTerminate(IOService *provider, IOOptionBits options)
{
    if (!__atomic_load_n(&fClosing, __ATOMIC_SEQ_CST)) __atomic_store_n(&fGone, true, __ATOMIC_SEQ_CST);
    if (fProv) fProv->revDetach(this);
    return super::willTerminate(provider, options);
}

void WsmFsRevUserClient::stop(IOService *provider)
{
    __atomic_store_n(&fGone, true, __ATOMIC_SEQ_CST);
    if (fProv) fProv->revDetach(this);
    super::stop(provider);
}

void WsmFsRevUserClient::free()
{
    if (fProv) {
        fProv->revDetach(this);   // normally done long before; idempotent
        fProv->release();
        fProv = nullptr;
    }
    super::free();
}

void WsmFsRevUserClient::closeRev()
{
    __atomic_store_n(&fClosing, true, __ATOMIC_SEQ_CST);
    if (fProv) fProv->revDetach(this);   // RCTRL = 0, slot freed, thread_wakeup(generation)
}

IOReturn WsmFsRevUserClient::clientClose()
{
    closeRev();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

// Process death. IOUserClient::clientDied() then calls clientClose() (once); closing first here costs nothing.
IOReturn WsmFsRevUserClient::clientDied()
{
    closeRev();
    return super::clientDied();
}

IOReturn WsmFsRevUserClient::checkUsable() const
{
    if (__atomic_load_n(&fClosing, __ATOMIC_SEQ_CST)) return kIOReturnAborted;
    if (!fProv || __atomic_load_n(&fGone, __ATOMIC_SEQ_CST) || fProv->revStopped()) return kIOReturnNotAttached;
    return kIOReturnSuccess;
}

IOReturn WsmFsRevUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                            IOExternalMethodDispatch *, OSObject *, void *)
{
    IOReturn ret;
    if (!arguments || selector >= WSMFS_UC_NUM_METHODS) return kIOReturnBadArgument;
    if (arguments->asyncWakePort != MACH_PORT_NULL) return kIOReturnUnsupported;   // synchronous calls only
    ret = checkUsable();
    if (ret != kIOReturnSuccess) return ret;
    // The base class validates the counts and sizes against sMethods[selector], then calls the handler with
    // target = this. It never writes through the dispatch pointer.
    return super::externalMethod(selector, arguments, const_cast<IOExternalMethodDispatch *>(&sMethods[selector]), this,
                                 nullptr);
}

IOReturn WsmFsRevUserClient::sInfo(OSObject *target, void *, IOExternalMethodArguments *a)
{
    WsmFsRevUserClient *me = OSDynamicCast(WsmFsRevUserClient, target);
    uint64_t out[WSMFS_UC_INFO_OUT];
    IOReturn ret;
    if (!me || !a || a->scalarInputCount != 0 || a->scalarOutputCount != WSMFS_UC_INFO_OUT || !a->scalarOutput)
        return kIOReturnBadArgument;
    ret = me->checkUsable();
    if (ret != kIOReturnSuccess) return ret;
    ret = me->fProv->revInfo(me, out);
    if (ret != kIOReturnSuccess) return ret;
    for (uint32_t i = 0; i < WSMFS_UC_INFO_OUT; i++) a->scalarOutput[i] = out[i];
    return kIOReturnSuccess;
}

IOReturn WsmFsRevUserClient::sWait(OSObject *target, void *, IOExternalMethodArguments *a)
{
    WsmFsRevUserClient *me = OSDynamicCast(WsmFsRevUserClient, target);
    uint64_t gen = 0;
    IOReturn ret;
    if (!me || !a || a->scalarInputCount != WSMFS_UC_WAIT_IN || !a->scalarInput ||
        a->scalarOutputCount != WSMFS_UC_WAIT_OUT || !a->scalarOutput)
        return kIOReturnBadArgument;
    ret = me->doWait(a->scalarInput[0], a->scalarInput[1], &gen);
    a->scalarOutput[0] = gen;
    return ret;
}

IOReturn WsmFsRevUserClient::sKick(OSObject *target, void *, IOExternalMethodArguments *a)
{
    WsmFsRevUserClient *me = OSDynamicCast(WsmFsRevUserClient, target);
    IOReturn ret;
    if (!me || !a || a->scalarInputCount != 0 || a->scalarOutputCount != 0) return kIOReturnBadArgument;
    ret = me->checkUsable();
    if (ret != kIOReturnSuccess) return ret;
    return me->fProv->revKick(me);
}

IOReturn WsmFsRevUserClient::sEnable(OSObject *target, void *, IOExternalMethodArguments *a)
{
    WsmFsRevUserClient *me = OSDynamicCast(WsmFsRevUserClient, target);
    IOReturn ret;
    if (!me || !a || a->scalarInputCount != WSMFS_UC_ENABLE_IN || !a->scalarInput || a->scalarOutputCount != 0)
        return kIOReturnBadArgument;
    if (a->scalarInput[0] > 1) return kIOReturnBadArgument;
    ret = me->checkUsable();
    if (ret != kIOReturnSuccess) return ret;
    return me->fProv->revSetIrq(me, a->scalarInput[0] == 1);
}

// WAIT: see the file comment. The generation lives in the provider (retained by us), so its address stays valid for
// the whole call even if the provider stops meanwhile. At most ~1 s per call.
IOReturn WsmFsRevUserClient::doWait(uint64_t seen, uint64_t timeoutMs, uint64_t *out)
{
    IOReturn ret = kIOReturnSuccess;
    WsmFsPCI *p = fProv;
    volatile uint64_t *genp;
    uint64_t deadline = 0;

    *out = 0;
    ret = checkUsable();
    if (ret != kIOReturnSuccess) {
        if (p) *out = p->revGen();
        return ret;
    }
    genp = p->revGenAddr();
    if (timeoutMs < 1) timeoutMs = 1;
    if (timeoutMs > 1000) timeoutMs = 1000;
    clock_interval_to_deadline((uint32_t)timeoutMs, kMillisecondScale, &deadline);

    for (;;) {
        wait_result_t wr;
        ret = checkUsable();
        if (ret != kIOReturnSuccess) break;
        if (!p->revIsOwner(this)) {   // detached by someone else (cannot happen without fClosing/fGone; be safe)
            ret = kIOReturnAborted;
            break;
        }
        if (__atomic_load_n(genp, __ATOMIC_SEQ_CST) != seen) break;
        if (mach_absolute_time() >= deadline) break;

        wr = assert_wait_deadline((event_t)genp, THREAD_ABORTSAFE, deadline);
        if (wr == THREAD_WAITING) {
            // We are on the wait queue now. Anything that changed before this point is seen by the re-check below;
            // anything after it comes with a thread_wakeup() on genp that finds us queued.
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(genp, __ATOMIC_SEQ_CST) != seen || checkUsable() != kIOReturnSuccess ||
                !p->revIsOwner(this))
                thread_wakeup((event_t)genp);   // cancel our own wait: thread_block returns at once
            wr = thread_block(THREAD_CONTINUE_NULL);
        }
        if (wr == THREAD_INTERRUPTED) {   // signal / abort: let the daemon handle it
            ret = kIOReturnAborted;
            break;
        }
        // THREAD_AWAKENED, THREAD_TIMED_OUT or a spurious wake-up: the loop re-checks everything, bounded by deadline.
    }
    *out = p->revGen();
    return ret;
}

IOReturn WsmFsRevUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    IOMemoryDescriptor *md = nullptr;
    IOReturn ret;
    if (!options || !memory) return kIOReturnBadArgument;
    *memory = nullptr;
    if (type != WSMFS_UC_MEM_REV) return kIOReturnBadArgument;
    ret = checkUsable();
    if (ret != kIOReturnSuccess) return ret;
    ret = fProv->revCopyMemory(this, &md);
    if (ret != kIOReturnSuccess) return ret;
    // Read-write, no cache bits of our own: IOUserClient::mapClientMemory64 merges the caller's kIOMapUserOptionsMask
    // bits (kIOMapAnywhere, the cache mode: the daemon asks for kIOMapCopybackCache) into these options, maps, and then
    // releases the descriptor. So `md` is handed over with the +1 reference from revCopyMemory.
    *options = 0;
    *memory = md;
    return kIOReturnSuccess;
}
