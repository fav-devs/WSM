/*
 * macfsd_iokit.c - the daemon's end of the kext user client (src/wsm-fs-kext/wsm_fs_uc.h): open WsmFsPCI with
 * WSMFS_UC_TYPE_REV, INFO, map the reverse region, WAIT for the interrupt, KICK the doorbell, ENABLE interrupts.
 * macOS only.
 */
#include "macfsd.h"
#include "wsm_fs_uc.h"
#include "wsm_rev_ring.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DEAD_AFTER_ERRORS 50          /* consecutive failed calls before the connection counts as gone */

static const char *kr_reason(kern_return_t kr)
{
    switch (kr) {
    case kIOReturnUnsupported:     return "no reverse channel (kext without the user client, or the device was started without rev=on)";
    case kIOReturnExclusiveAccess: return "another process holds the reverse channel (is a second wsm-macfsd running?)";
    case kIOReturnNotPrivileged:   return "not running as root";
    case kIOReturnNotAttached:     return "the device stopped";
    case kIOReturnNoDevice:        return "no device";
    default:                       return "error";
    }
}

static int conn_gone(kern_return_t kr)
{
    return kr == kIOReturnNotAttached || kr == kIOReturnNoDevice || kr == (kern_return_t)MACH_SEND_INVALID_DEST ||
           kr == (kern_return_t)MACH_SEND_INVALID_RIGHT;
}

static void note_result(struct macfsd_io *io, kern_return_t kr)
{
    if (kr == kIOReturnSuccess) { __atomic_store_n(&io->errors, 0, __ATOMIC_RELAXED); return; }
    if (conn_gone(kr) || __atomic_add_fetch(&io->errors, 1, __ATOMIC_RELAXED) >= DEAD_AFTER_ERRORS) {
        if (!__atomic_load_n(&io->dead, __ATOMIC_ACQUIRE)) macfsd_log("user client call failed (0x%x: %s): re-attaching", (unsigned)kr, kr_reason(kr));
        __atomic_store_n(&io->dead, 1, __ATOMIC_RELEASE);
    }
}

int macfsd_io_open(struct macfsd_io *io, char *err, size_t ecap)
{
    static const struct { IOOptionBits bits; const char *name; } modes[] = {
        { kIOMapCopybackCache, "copyback" },
        { kIOMapWriteCombineCache, "writecombine" },
        { kIOMapDefaultCache, "default" },
    };
    io_service_t svc;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr;
    uint64_t info[WSMFS_UC_INFO_OUT];
    uint32_t info_n = WSMFS_UC_INFO_OUT;
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    const char *why;
    size_t m;

    memset(io, 0, sizeof(*io));
    if (err && ecap) err[0] = 0;
    svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("WsmFsPCI"));
    if (svc == IO_OBJECT_NULL) {
        snprintf(err, ecap, "no WsmFsPCI device (WsmFsClient.kext not loaded, or no wsm-fs-pci device in this VM)");
        return -1;
    }
    kr = IOServiceOpen(svc, mach_task_self(), WSMFS_UC_TYPE_REV, &conn);
    IOObjectRelease(svc);
    if (kr != kIOReturnSuccess) {
        snprintf(err, ecap, "cannot open the reverse channel: %s (0x%x)", kr_reason(kr), (unsigned)kr);
        return -1;
    }

    memset(info, 0, sizeof(info));
    kr = IOConnectCallScalarMethod(conn, WSMFS_UC_INFO, NULL, 0, info, &info_n);
    if (kr != kIOReturnSuccess || info_n < WSMFS_UC_INFO_OUT) {
        snprintf(err, ecap, "user client INFO failed (0x%x)", (unsigned)kr);
        IOServiceClose(conn);
        return -1;
    }
    if (!(info[0] & WSMFS_FEAT_REVERSE) || info[1] != WSMFS_REV_OFF || info[2] != WSMFS_REV_SIZE) {
        snprintf(err, ecap, "no reverse channel on this device (features 0x%llx, offset 0x%llx, size 0x%llx)",
                 (unsigned long long)info[0], (unsigned long long)info[1], (unsigned long long)info[2]);
        IOServiceClose(conn);
        return -1;
    }

    for (m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        addr = 0;
        size = 0;
        kr = IOConnectMapMemory64(conn, WSMFS_UC_MEM_REV, mach_task_self(), &addr, &size, kIOMapAnywhere | modes[m].bits);
        if (kr == kIOReturnSuccess) break;
        macfsd_log("mapping the reverse region with cache mode %s failed (0x%x)", modes[m].name, (unsigned)kr);
    }
    if (kr != kIOReturnSuccess) {
        snprintf(err, ecap, "cannot map the reverse region (0x%x)", (unsigned)kr);
        IOServiceClose(conn);
        return -1;
    }
    why = wsmr_check_geometry((void *)(uintptr_t)addr, (size_t)size);
    if (why) {
        snprintf(err, ecap, "reverse region unusable: %s", why);
        IOConnectUnmapMemory64(conn, WSMFS_UC_MEM_REV, mach_task_self(), addr);
        IOServiceClose(conn);
        return -1;
    }

    io->conn = conn;
    io->addr = addr;
    io->size = size;
    io->cache_mode = modes[m].name;
    io->features = info[0];
    io->last_gen = info[3];
    io->irq_kind = info[4];
    macfsd_log("reverse channel mapped: %llu MiB, cache mode %s, interrupt %s", (unsigned long long)(size >> 20),
               io->cache_mode, io->irq_kind == 1 ? "MSI" : io->irq_kind == 2 ? "INTx" : "none (polling, 100 ms latency)");
    return 0;
}

void macfsd_io_close(struct macfsd_io *io)
{
    if (io->conn == IO_OBJECT_NULL) return;
    if (io->addr) IOConnectUnmapMemory64(io->conn, WSMFS_UC_MEM_REV, mach_task_self(), (mach_vm_address_t)io->addr);
    IOServiceClose(io->conn);       /* the kext clears RCTRL.IRQ and frees the client slot */
    io->conn = IO_OBJECT_NULL;
    io->addr = io->size = 0;
}

int macfsd_io_enable(struct macfsd_io *io, int on)
{
    uint64_t in[WSMFS_UC_ENABLE_IN];
    kern_return_t kr;
    in[0] = on ? 1 : 0;
    kr = IOConnectCallScalarMethod(io->conn, WSMFS_UC_ENABLE, in, WSMFS_UC_ENABLE_IN, NULL, NULL);
    if (kr != kIOReturnSuccess) {
        macfsd_log("ENABLE(%d) failed (0x%x: %s)", on, (unsigned)kr, kr_reason(kr));
        note_result(io, kr);
        return -1;
    }
    return 0;
}

/* Called only on the guest's dispatcher thread. */
void macfsd_io_wait(struct macfsd_io *io, uint32_t timeout_ms)
{
    uint64_t in[WSMFS_UC_WAIT_IN], out[WSMFS_UC_WAIT_OUT];
    uint32_t out_n = WSMFS_UC_WAIT_OUT;
    kern_return_t kr;
    if (timeout_ms < 1) timeout_ms = 1;
    if (timeout_ms > 1000) timeout_ms = 1000;
    if (__atomic_load_n(&io->dead, __ATOMIC_ACQUIRE)) { usleep(timeout_ms * 1000u); return; }
    in[0] = io->last_gen;
    in[1] = timeout_ms;
    out[0] = io->last_gen;
    kr = IOConnectCallScalarMethod(io->conn, WSMFS_UC_WAIT, in, WSMFS_UC_WAIT_IN, out, &out_n);
    if (kr == kIOReturnSuccess) {
        if (out_n >= 1) io->last_gen = out[0];
        __atomic_store_n(&io->errors, 0, __ATOMIC_RELAXED);
        return;
    }
    if (kr == kIOReturnAborted) return;          /* closing, or the thread was interrupted: the caller loops */
    note_result(io, kr);
    usleep(timeout_ms * 1000u);                  /* never spin on a failing call */
}

/* Called from workers (any thread, possibly with a per-thread user identity) and the FSEvents queue. */
void macfsd_io_kick(struct macfsd_io *io)
{
    kern_return_t kr;
    if (__atomic_load_n(&io->dead, __ATOMIC_ACQUIRE)) return;
    kr = IOConnectCallScalarMethod(io->conn, WSMFS_UC_KICK, NULL, 0, NULL, NULL);
    if (kr != kIOReturnSuccess) note_result(io, kr);
}
