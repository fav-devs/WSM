// WsmBusUserClient: the user-space door into WsmBus.kext (contract: ../wsm_bus_uc.h). One instance per IOServiceOpen.
// All state below is read and written with the provider's work-loop gate held.
#pragma once
#include <IOKit/IOUserClient.h>
#include "WsmBusPCI.hpp"

class WsmBusUserClient : public IOUserClient {
    OSDeclareDefaultStructors(WsmBusUserClient)

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientDied() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

    // Unmap a channel from the client's task (the channel is closing). Gate held.
    void revoke(uint32_t chan);

    uint64_t fPending = 0;                         // channels with news since the last WAIT
    IOMemoryMap *fMaps[WSMBUS_MAX_CHANNELS] = {};  // mappings made by MAP, revoked on close
    bool fAdmin = false;
    bool fClosing = false;

private:
    WsmBusPCI *fBus = nullptr;
    task_t fTask = nullptr;

    static IOReturn sGetInfo(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sGetDevice(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sGetDesc(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sOpen(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sClose(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sMap(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sNotify(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sWait(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sClock(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sBalloon(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sMemReport(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static IOReturn sFreeHint(WsmBusUserClient *me, void *, IOExternalMethodArguments *a);
    static const IOExternalMethodDispatch sMethods[WSMBUS_UC_COUNT];
};
