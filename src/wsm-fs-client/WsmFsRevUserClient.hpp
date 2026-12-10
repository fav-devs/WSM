// WsmFsRevUserClient: IOKit user client of WsmFsPCI for the reverse channel (docs/mac-in-windows.md). The ABI is
// src/wsm-fs-kext/wsm_fs_uc.h. Created only by WsmFsPCI::newUserClient: root only, one at a time, only on a device
// that advertises the reverse channel. Classic IOUserClient API (externalMethod + IOExternalMethodDispatch).
#pragma once

#include <IOKit/IOUserClient.h>
#include "WsmFsPCI.hpp"

extern "C" {
#include "wsm_fs_uc.h"
}

class WsmFsRevUserClient : public IOUserClient {
    OSDeclareDefaultStructors(WsmFsRevUserClient)

public:
    using IOUserClient::initWithTask;
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    bool willTerminate(IOService *provider, IOOptionBits options) override;
    void free() override;

    IOReturn clientClose() override;
    IOReturn clientDied() override;

    using IOUserClient::externalMethod;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;

    using IOUserClient::clientMemoryForType;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;

private:
    WsmFsPCI *fProv = nullptr;      // retained from start() to free(): the WAIT event address lives in it
    volatile bool fClosing = false; // the daemon closed the connection (or died): WAIT returns kIOReturnAborted
    volatile bool fGone = false;    // the provider is terminating: every method returns kIOReturnNotAttached

    IOReturn checkUsable() const;
    void closeRev();
    IOReturn doWait(uint64_t seen, uint64_t timeoutMs, uint64_t *gen);

    static IOReturn sInfo(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sWait(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sKick(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static IOReturn sEnable(OSObject *target, void *reference, IOExternalMethodArguments *args);
    static const IOExternalMethodDispatch sMethods[WSMFS_UC_NUM_METHODS];
};
