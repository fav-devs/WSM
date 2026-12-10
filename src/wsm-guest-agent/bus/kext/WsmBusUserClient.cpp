// WsmBusUserClient.cpp - see WsmBusUserClient.hpp. Argument shapes are checked by IOKit from sMethods before any call.
#include "WsmBusUserClient.hpp"

#define super IOUserClient
OSDefineMetaClassAndStructors(WsmBusUserClient, IOUserClient)

#define M(fn) ((IOExternalMethodAction)&WsmBusUserClient::fn)
const IOExternalMethodDispatch WsmBusUserClient::sMethods[WSMBUS_UC_COUNT] = {
    /* GET_INFO   */ { M(sGetInfo), 0, 0, 6, 0 },
    /* GET_DEVICE */ { M(sGetDevice), 1, 0, 0, sizeof(struct wsmbus_uc_device) },
    /* GET_DESC   */ { M(sGetDesc), 1, 0, 0, kIOUCVariableStructureSize },
    /* OPEN       */ { M(sOpen), 3, kIOUCVariableStructureSize, 1, 0 },
    /* CLOSE      */ { M(sClose), 1, 0, 0, 0 },
    /* MAP        */ { M(sMap), 1, 0, 4, 0 },
    /* NOTIFY     */ { M(sNotify), 1, 0, 0, 0 },
    /* WAIT       */ { M(sWait), 2, 0, 1, 0 },
    /* CLOCK      */ { M(sClock), 0, 0, 3, 0 },
    /* BALLOON    */ { M(sBalloon), 2, 0, 5, 0 },
    /* MEM_REPORT */ { M(sMemReport), 0, sizeof(struct wsmbus_mem_guest), 0, sizeof(struct wsmbus_mem_host) },
    /* FREE_HINT  */ { M(sFreeHint), 1, 0, 2, 0 },
};

bool WsmBusUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
    if (!super::initWithTask(owningTask, securityID, type)) return false;
    fTask = owningTask;
    fAdmin = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    return true;
}

bool WsmBusUserClient::start(IOService *provider)
{
    fBus = OSDynamicCast(WsmBusPCI, provider);
    return fBus && super::start(provider);
}

IOReturn WsmBusUserClient::clientClose()
{
    fClosing = true;
    if (fBus) fBus->ucGone(this);   // closes every channel we hold, revokes our mappings, wakes our waiters
    terminate();
    return kIOReturnSuccess;
}

IOReturn WsmBusUserClient::clientDied()
{
    return clientClose();
}

void WsmBusUserClient::revoke(uint32_t chan)
{
    if (chan >= WSMBUS_MAX_CHANNELS) return;
    if (IOMemoryMap *m = fMaps[chan]) {
        fMaps[chan] = nullptr;
        m->unmap();
        m->release();
    }
    fPending |= 1ull << chan;
}

IOReturn WsmBusUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                          IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (selector >= WSMBUS_UC_COUNT || fClosing) return kIOReturnBadArgument;
    dispatch = (IOExternalMethodDispatch *)&sMethods[selector];
    target = this;
    reference = nullptr;
    return super::externalMethod(selector, args, dispatch, target, reference);
}

static bool chanArg(const IOExternalMethodArguments *a, uint32_t *chan)
{
    if (a->scalarInput[0] == 0 || a->scalarInput[0] >= WSMBUS_MAX_CHANNELS) return false;
    *chan = (uint32_t)a->scalarInput[0];
    return true;
}

IOReturn WsmBusUserClient::sGetInfo(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    return me->fBus->ucGetInfo(a->scalarOutput);
}

IOReturn WsmBusUserClient::sGetDevice(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan;
    if (!chanArg(a, &chan)) return kIOReturnBadArgument;
    return me->fBus->ucGetDevice(me, chan, (struct wsmbus_uc_device *)a->structureOutput);
}

IOReturn WsmBusUserClient::sGetDesc(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan, len = a->structureOutputSize;
    if (!chanArg(a, &chan) || !a->structureOutput || a->structureOutputDescriptor) return kIOReturnBadArgument;
    if (len > WSMBUS_DESC_MAX) len = WSMBUS_DESC_MAX;
    IOReturn r = me->fBus->ucGetDesc(chan, a->structureOutput, &len);
    if (r == kIOReturnSuccess) a->structureOutputSize = len;
    return r;
}

IOReturn WsmBusUserClient::sOpen(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan;
    int32_t status = WSMBUS_E_IO;
    if (!chanArg(a, &chan) || a->structureInputSize > 1024 || a->structureInputDescriptor) return kIOReturnBadArgument;
    IOReturn r = me->fBus->ucOpen(me, chan, (uint32_t)a->scalarInput[1], (uint32_t)a->scalarInput[2], a->structureInput,
                                  a->structureInputSize, &status);
    a->scalarOutput[0] = (uint64_t)(int64_t)status;
    return r;
}

IOReturn WsmBusUserClient::sClose(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan;
    if (!chanArg(a, &chan)) return kIOReturnBadArgument;
    return me->fBus->ucClose(me, chan);
}

IOReturn WsmBusUserClient::sMap(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan;
    if (!chanArg(a, &chan)) return kIOReturnBadArgument;
    return me->fBus->ucMap(me, chan, me->fTask, a->scalarOutput);
}

IOReturn WsmBusUserClient::sNotify(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    uint32_t chan;
    if (!chanArg(a, &chan)) return kIOReturnBadArgument;
    return me->fBus->ucNotify(me, chan);
}

IOReturn WsmBusUserClient::sWait(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    return me->fBus->ucWait(me, a->scalarInput[0], (uint32_t)a->scalarInput[1], &a->scalarOutput[0]);
}

IOReturn WsmBusUserClient::sClock(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    return me->fBus->ucClock(a->scalarOutput);
}

IOReturn WsmBusUserClient::sBalloon(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    return me->fBus->ucBalloon(me, a->scalarInput[0], a->scalarInput[1], a->scalarOutput);
}

IOReturn WsmBusUserClient::sFreeHint(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    return me->fBus->ucFreeHint(me, a->scalarInput[0], a->scalarOutput);
}

IOReturn WsmBusUserClient::sMemReport(WsmBusUserClient *me, void *, IOExternalMethodArguments *a)
{
    if (!a->structureInput || a->structureInputDescriptor || !a->structureOutput || a->structureOutputDescriptor)
        return kIOReturnBadArgument;
    return me->fBus->ucMemReport(me, (const struct wsmbus_mem_guest *)a->structureInput,
                                 (struct wsmbus_mem_host *)a->structureOutput);
}
