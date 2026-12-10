/*
 * wsm_fs_uc.h - IOKit user client of WsmFsPCI for the reverse channel (docs/mac-in-windows.md), shared by the kext
 * (src/wsm-fs-client/WsmFsRevUserClient.cpp) and the Mac daemon (src/wsm-macfs-daemon/macfsd_iokit.c). Plain C.
 *
 * Open:   service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("WsmFsPCI"));
 *         IOServiceOpen(service, mach_task_self(), WSMFS_UC_TYPE_REV, &conn);
 *         Root only (kIOClientPrivilegeAdministrator), one client at a time (a second open gets kIOReturnExclusiveAccess),
 *         and only on a device whose FEATURES register has WSMFS_FEAT_REVERSE with the expected ROFF/RSIZE
 *         (otherwise kIOReturnUnsupported).
 * Memory: IOConnectMapMemory64(conn, WSMFS_UC_MEM_REV, mach_task_self(), &addr, &size, kIOMapAnywhere | <cache mode>)
 *         maps exactly the reverse region, BAR1 [WSMFS_REV_OFF, WSMFS_REV_OFF + WSMFS_REV_SIZE): never the forward
 *         slots and never the registers. Try kIOMapCopybackCache first (as the kext does for BAR1), then
 *         kIOMapWriteCombineCache, then kIOMapDefaultCache.
 * Close:  IOServiceClose (or process death) clears RCTRL.IRQ, wakes a blocked WAIT and frees the client slot.
 */
#ifndef WSM_FS_UC_H
#define WSM_FS_UC_H

#define WSMFS_UC_TYPE_REV   0x57525643u    /* 'WRVC': the type argument of IOServiceOpen */
#define WSMFS_UC_MEM_REV    0u             /* memory type for IOConnectMapMemory64 */

enum wsmfs_uc_selector {
    /* INFO: no input. Output scalars (5): [0] FEATURES register, [1] ROFF, [2] RSIZE, [3] current interrupt generation,
     * [4] interrupt kind (0 none: WAIT then only times out, 1 MSI, 2 INTx). */
    WSMFS_UC_INFO = 0,
    /* WAIT: input scalars (2): [0] the generation the caller last saw, [1] timeout in ms (clamped to 1..1000).
     * Returns as soon as the generation differs from [0] (at once if it already does) or the timeout passed.
     * Output scalars (1): [0] the current generation. kIOReturnSuccess in both cases (compare the generation);
     * kIOReturnAborted when the client is closing or the thread was interrupted; kIOReturnNotAttached when the device
     * stopped. The generation increases by one for every reverse-channel interrupt (IRQ_STATUS bit REV, or any MSI
     * while RCTRL.IRQ is set: a spurious wake-up is harmless). */
    WSMFS_UC_WAIT = 1,
    /* KICK: no input, no output. Writes RDOORBELL (guest -> host: "I posted replies/events and you said you sleep"). */
    WSMFS_UC_KICK = 2,
    /* ENABLE: input scalars (1): [0] 1 = set RCTRL.IRQ (interrupts for this client), 0 = clear it. */
    WSMFS_UC_ENABLE = 3,
    WSMFS_UC_NUM_METHODS = 4,
};

#define WSMFS_UC_INFO_OUT   5u
#define WSMFS_UC_WAIT_IN    2u
#define WSMFS_UC_WAIT_OUT   1u
#define WSMFS_UC_ENABLE_IN  1u

#endif /* WSM_FS_UC_H */
