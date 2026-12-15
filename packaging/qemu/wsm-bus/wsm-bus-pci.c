/*
 * wsm-bus-pci: the WSM bus transport (docs/wsm-bus.md, wire contract src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h).
 *
 * Sibling of wsm-fs-pci (same register conventions, same MSI/INTx handling), but deliberately DUMB: QEMU only provides
 *   BAR0  4 KiB of registers (ID, CTRL, DOORBELL, IRQ_STATUS, sizes, counters)
 *   BAR1  RAM backed by a NAMED Windows section, so the WSM host service (wsmd's device host) maps the very same memory
 *         and serves every channel ring from its own process. QEMU never parses a frame.
 *   two named auto-reset events: "<name>.doorbell" (QEMU sets it when the guest writes DOORBELL) and "<name>.irq" (the host
 *         service sets it; a QEMU thread turns it into the guest interrupt).
 * Consequences: wsmd can restart (or crash) without touching the VM, the bus can be extended without rebuilding QEMU, and a
 * bug in a device bridge cannot corrupt QEMU's heap. wsm-fs-pci is not modified.
 *
 * Balloon (device version 2, docs/adaptive-memory.md): the guest kext lists pages of its own RAM that it took away from
 * macOS (BAL_LIST + BAL_CMD); QEMU drops the Windows memory behind them, so the VM's footprint on the PC follows what
 * macOS really uses. This part has to live in QEMU, not wsmd: only QEMU's own process can drop QEMU's memory.
 * Off unless asked for (balloon=off is the default). WSM's guest RAM is a shared, pagefile-backed section
 * (memory-backend-ram,share=on: reims-vgpu's library maps guest buffers from it), and on such RAM only the trim modes
 * are used: DiscardVirtualMemory / MEM_RESET / MEM_DECOMMIT are for private memory, and discard on the section hung the
 * guest (docs/adaptive-memory.md, "Section-backed RAM").
 *
 * Usage:  -device wsm-bus-pci,name=<vm id>[,size=64][,msi=on][,balloon=off|trim|trim-reset|discard|reset|decommit]
 *   objects: Local\WSM.Bus.<name>.shm (section, size MiB), Local\WSM.Bus.<name>.doorbell, Local\WSM.Bus.<name>.irq (events)
 *   Local\ = the creating user's session namespace: only processes of the same logon session (wsmd) can open them; the
 *   default DACL (creator + SYSTEM + admins) applies.
 * Build: packaging/qemu/wsm-bus/add-to-tree.sh <qemu source tree> copies this file and wsm_bus_proto.h into hw/virtio/ and
 *   adds it to meson.build (same place as wsm-fs-pci.c). Windows hosts only (the WSM QEMU build is MSYS2 CLANG64).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "qemu/main-loop.h"
#include "qemu/aio.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/core/boards.h"
#include "qemu/bitmap.h"
#include "qemu/timer.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "migration/vmstate.h"
#include "wsm_bus_proto.h"

#ifndef _WIN32
#error "wsm-bus-pci needs Windows named sections (the WSM QEMU build); a POSIX port would use shm_open + eventfd"
#endif

#define TYPE_WSM_BUS_PCI "wsm-bus-pci"
OBJECT_DECLARE_SIMPLE_TYPE(WsmBusState, WSM_BUS_PCI)

struct WsmBusState {
    PCIDevice parent_obj;
    MemoryRegion regs;          /* BAR0 */
    MemoryRegion win;           /* BAR1, backed by the section view */
    char *name;
    uint32_t size_mib;
    bool use_msi;

    HANDLE section, doorbell_ev, irq_ev, quit_ev;
    void *view;
    uint64_t size;

    uint64_t ctrl;              /* qatomic */
    uint64_t irq_status;        /* BQL */
    uint64_t stat_doorbells, stat_irqs;   /* qatomic */
    QemuThread irq_thread;
    bool thread_started;

    /* balloon (BQL) */
    char *balloon;              /* property: off (default), trim, trim-reset, discard, reset, decommit */
    int bal_mode;               /* enum wsmbus_bal_mode actually in use */
    bool bal_shared;            /* guest RAM is a shared section (share=on) */
    uint64_t bal_reset_refused; /* trim-reset: MEM_RESET calls Windows refused (the pages were trimmed anyway) */
    uint64_t bal_list;          /* guest-physical address of the run list */
    uint64_t bal_status;
    uint64_t bal_pages;         /* qatomic: pages released and not reclaimed */
    uint64_t bal_ns;            /* qatomic */
    unsigned long *bal_map;     /* one bit per 4 KiB page of the machine's RAM: released */
    uint64_t bal_map_pages;
};

static struct wsmbus_shm_hdr *bus_hdr(WsmBusState *s) { return (struct wsmbus_shm_hdr *)s->view; }

/* ---- interrupt (main loop, BQL held) ---- */
static void wsm_bus_raise_bh(void *opaque)
{
    WsmBusState *s = opaque;
    PCIDevice *pdev = PCI_DEVICE(s);

    if (!(qatomic_read(&s->ctrl) & WSMBUS_CTRL_IRQ_ENABLE)) {
        return;
    }
    s->irq_status = 1;
    qatomic_inc(&s->stat_irqs);
    if (msi_enabled(pdev)) {
        msi_notify(pdev, 0);
    } else {
        pci_set_irq(pdev, 1);
    }
}

/* The host service sets "<name>.irq" (after its want-irq handshake in shared memory); we forward it. */
static void *wsm_bus_irq_thread(void *opaque)
{
    WsmBusState *s = opaque;
    HANDLE hs[2] = { s->quit_ev, s->irq_ev };

    for (;;) {
        DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
        if (w != WAIT_OBJECT_0 + 1) {
            break;                  /* quit, or a wait failure: stop forwarding */
        }
        aio_bh_schedule_oneshot(qemu_get_aio_context(), wsm_bus_raise_bh, s);
    }
    return NULL;
}

/* ---- balloon ---- */
#define BAL_PAGE 4096u
typedef ULONG (WINAPI *DiscardVirtualMemoryFn)(PVOID, SIZE_T);
static DiscardVirtualMemoryFn discard_virtual_memory;   /* Windows 8.1+; looked up once */

/* Guest-physical [gpa, gpa + len) -> host address, only if it is all ordinary guest RAM (the machine's RAM backend).
   Refuses MMIO, ROM, this device's own BAR1 and every other RAM-like region (a hostile guest must not be able to drop
   QEMU's own buffers). *page = index of the first page inside the RAM backend, for the bitmap. */
static bool wsm_bus_bal_lookup(uint64_t gpa, uint64_t len, uint8_t **hva, uint64_t *page)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    MemoryRegionSection sec;
    bool ok = false;

    if (!ms->ram || !len || (gpa | len) & (BAL_PAGE - 1) || gpa + len < gpa) {
        return false;
    }
    sec = memory_region_find(get_system_memory(), gpa, len);
    if (!sec.mr) {
        return false;
    }
    if (sec.mr == ms->ram && int128_get64(sec.size) == len && !memory_region_is_rom(sec.mr) &&
        (sec.offset_within_region & (BAL_PAGE - 1)) == 0) {
        *hva = (uint8_t *)memory_region_get_ram_ptr(sec.mr) + sec.offset_within_region;
        *page = sec.offset_within_region / BAL_PAGE;
        ok = true;
    }
    memory_region_unref(sec.mr);
    return ok;
}

/* Takes [hva, hva + len) out of QEMU's working set. VirtualUnlock on memory that is not locked does exactly that and then
   fails with ERROR_NOT_LOCKED (documented); any other error is a real failure. On a section view the pages stay in the
   section: Windows moves them to its modified list, compresses or writes them out, and reuses the RAM; a later touch
   (the guest's, WHPX's or a second view's) faults them back in with their contents. */
static bool wsm_bus_bal_trim(uint8_t *hva, size_t len)
{
    if (VirtualUnlock(hva, len)) {
        return true;    /* it was locked (nothing in QEMU locks guest RAM); now it is not, and out of the working set */
    }
    return GetLastError() == ERROR_NOT_LOCKED;
}

static bool wsm_bus_bal_release(WsmBusState *s, uint8_t *hva, size_t len)
{
    switch (s->bal_mode) {
    case WSMBUS_BAL_MODE_TRIM:
        return wsm_bus_bal_trim(hva, len);
    case WSMBUS_BAL_MODE_TRIM_RESET:
        /* MEM_RESET marks the pages clean, so the trim frees them without a write; refused (a Windows that does not
           take it on a view) is not an error: the trim alone still returns the RAM. */
        if (!VirtualAlloc(hva, len, MEM_RESET, PAGE_READWRITE)) {
            if (!s->bal_reset_refused++) {
                warn_report("wsm-bus-pci: MEM_RESET on the guest RAM's section view was refused (%lu); trimming only",
                            (unsigned long)GetLastError());
            }
        }
        return wsm_bus_bal_trim(hva, len);
    case WSMBUS_BAL_MODE_DISCARD:
        if (discard_virtual_memory && discard_virtual_memory(hva, len) == ERROR_SUCCESS) {
            return true;
        }
        /* fall through: the same effect the older way */
    case WSMBUS_BAL_MODE_RESET:
        if (!VirtualAlloc(hva, len, MEM_RESET, PAGE_READWRITE)) {
            return false;
        }
        VirtualUnlock(hva, len);   /* not locked: fails, but takes the pages out of the working set (documented trick) */
        return true;
    case WSMBUS_BAL_MODE_DECOMMIT:
        return VirtualFree(hva, len, MEM_DECOMMIT) != 0;
    default:
        return true;
    }
}

static bool wsm_bus_bal_reclaim(WsmBusState *s, uint8_t *hva, size_t len)
{
    if (s->bal_mode == WSMBUS_BAL_MODE_DECOMMIT) {
        return VirtualAlloc(hva, len, MEM_COMMIT, PAGE_READWRITE) == hva;
    }
    return true;   /* trimmed / discarded / reset pages come back by themselves on the next touch (zero or old data) */
}

static void wsm_bus_bal_cmd(WsmBusState *s, uint64_t val)
{
    PCIDevice *pdev = PCI_DEVICE(s);
    struct wsmbus_bal_run runs[WSMBUS_BAL_RUNS_MAX];
    uint32_t count = (uint32_t)(val & 0xFFFF), op = (uint32_t)((val >> 16) & 0xFF), done = 0;
    uint32_t err = 0;
    int64_t t0 = get_clock();

    if (!count || count > WSMBUS_BAL_RUNS_MAX || (op != WSMBUS_BAL_OP_RELEASE && op != WSMBUS_BAL_OP_RECLAIM) ||
        (s->bal_list & (BAL_PAGE - 1)) || !s->bal_map ||
        pci_dma_read(pdev, s->bal_list, runs, count * sizeof(runs[0])) != MEMTX_OK) {
        s->bal_status = WSMBUS_BAL_E_LIST;
        return;
    }
    for (; done < count; done++) {
        uint64_t len = (uint64_t)runs[done].pages * BAL_PAGE, first, already;
        uint8_t *hva;

        if (!runs[done].pages || !wsm_bus_bal_lookup(runs[done].gpa, len, &hva, &first) ||
            first + runs[done].pages > s->bal_map_pages) {
            err = WSMBUS_BAL_E_RANGE;
            break;
        }
        already = bitmap_count_one_with_offset(s->bal_map, first, runs[done].pages);
        if (op == WSMBUS_BAL_OP_RELEASE) {
            if (!wsm_bus_bal_release(s, hva, len)) {
                err = WSMBUS_BAL_E_HOST;
                break;
            }
            bitmap_set(s->bal_map, first, runs[done].pages);
            qatomic_add(&s->bal_pages, runs[done].pages - already);
        } else {
            if (!wsm_bus_bal_reclaim(s, hva, len)) {
                err = WSMBUS_BAL_E_HOST;
                break;
            }
            bitmap_clear(s->bal_map, first, runs[done].pages);
            qatomic_sub(&s->bal_pages, already);
        }
    }
    qatomic_add(&s->bal_ns, (uint64_t)(get_clock() - t0));
    s->bal_status = err | ((uint64_t)done << 32);
}

/* Every page back (VM reset, unplug): a new macOS must find all of its RAM usable. */
static void wsm_bus_bal_reset(WsmBusState *s)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    if (s->bal_map && s->bal_mode == WSMBUS_BAL_MODE_DECOMMIT && ms->ram &&
        !bitmap_empty(s->bal_map, s->bal_map_pages)) {
        uint8_t *base = memory_region_get_ram_ptr(ms->ram);
        if (VirtualAlloc(base, memory_region_size(ms->ram), MEM_COMMIT, PAGE_READWRITE) != base) {
            /* Committing what is already committed is a no-op; this failing means Windows is out of commit and the
               guest would fault on the decommitted pages: stop rather than run a guest with holes in its RAM. */
            error_report("wsm-bus-pci: cannot give the guest its RAM back (out of commit): %lu",
                         (unsigned long)GetLastError());
            abort();
        }
    }
    if (s->bal_map) {
        bitmap_zero(s->bal_map, s->bal_map_pages);
    }
    qatomic_set(&s->bal_pages, 0);
    s->bal_status = 0;
    s->bal_list = 0;
}

static bool wsm_bus_bal_init(WsmBusState *s, Error **errp)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    const char *m = s->balloon ? s->balloon : "off";

    if (!strcmp(m, "trim")) {
        s->bal_mode = WSMBUS_BAL_MODE_TRIM;
    } else if (!strcmp(m, "trim-reset")) {
        s->bal_mode = WSMBUS_BAL_MODE_TRIM_RESET;
    } else if (!strcmp(m, "discard")) {
        s->bal_mode = WSMBUS_BAL_MODE_DISCARD;
    } else if (!strcmp(m, "reset")) {
        s->bal_mode = WSMBUS_BAL_MODE_RESET;
    } else if (!strcmp(m, "decommit")) {
        s->bal_mode = WSMBUS_BAL_MODE_DECOMMIT;
    } else if (!strcmp(m, "off")) {
        s->bal_mode = WSMBUS_BAL_MODE_OFF;
    } else {
        error_setg(errp, "wsm-bus-pci: balloon= must be off, trim, trim-reset, discard, reset or decommit");
        return false;
    }
    s->bal_shared = ms->ram && ms->ram->ram_block && qemu_ram_is_shared(ms->ram->ram_block);
    if (s->bal_shared && (s->bal_mode == WSMBUS_BAL_MODE_DISCARD || s->bal_mode == WSMBUS_BAL_MODE_RESET ||
                          s->bal_mode == WSMBUS_BAL_MODE_DECOMMIT)) {
        /* Those calls are for private memory. On the section a second view (reims-vgpu's library) and WHPX share,
           decommit is refused, and discard hung the guest: use the one call that only touches QEMU's working set. */
        warn_report("wsm-bus-pci: guest RAM is a shared section (share=on); balloon=%s is for private RAM, using trim", m);
        s->bal_mode = WSMBUS_BAL_MODE_TRIM;
    }
    if (s->bal_mode != WSMBUS_BAL_MODE_OFF && ram_block_discard_is_disabled()) {
        /* something (VFIO, ...) needs all guest RAM to stay where it is */
        warn_report("wsm-bus-pci: RAM discard is disabled in this VM; the balloon only counts");
        s->bal_mode = WSMBUS_BAL_MODE_OFF;
    }
    if (!discard_virtual_memory) {
        discard_virtual_memory = (DiscardVirtualMemoryFn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"),
                                                                               "DiscardVirtualMemory");
    }
    if (ms->ram) {
        s->bal_map_pages = memory_region_size(ms->ram) / BAL_PAGE;
        s->bal_map = bitmap_new(s->bal_map_pages);
    }
    return true;
}

static uint64_t wsm_bus_bal_caps(WsmBusState *s)
{
    uint64_t caps = 0;
    if (s->bal_mode != WSMBUS_BAL_MODE_OFF) {
        caps |= WSMBUS_BAL_CAP_RELEASE;
    }
    if (s->bal_mode == WSMBUS_BAL_MODE_DECOMMIT) {
        caps |= WSMBUS_BAL_CAP_UNCOMMIT;
    }
    if (s->bal_mode == WSMBUS_BAL_MODE_TRIM || s->bal_mode == WSMBUS_BAL_MODE_TRIM_RESET) {
        caps |= WSMBUS_BAL_CAP_ZERO;
    }
    if (s->bal_shared) {
        caps |= WSMBUS_BAL_CAP_SHARED_RAM;
    }
    return caps | ((uint64_t)s->bal_mode << 32);
}

/* ---- registers (BAR0) ---- */
static uint64_t wsm_bus_reg_read(WsmBusState *s, hwaddr reg)
{
    switch (reg) {
    case WSMBUS_REG_ID:         return WSMBUS_ID_MAGIC | ((uint64_t)WSMBUS_ID_VERSION << 32);
    case WSMBUS_REG_CTRL:       return qatomic_read(&s->ctrl);
    case WSMBUS_REG_IRQ_STATUS: return s->irq_status;
    case WSMBUS_REG_SHM_SIZE:   return s->size;
    case WSMBUS_REG_HOST_LINK:
        return qatomic_read(&bus_hdr(s)->magic) == WSMBUS_SHM_MAGIC &&
               qatomic_read(&bus_hdr(s)->host_state) == WSMBUS_PEER_READY;
    case WSMBUS_REG_STAT_DOORB: return qatomic_read(&s->stat_doorbells);
    case WSMBUS_REG_STAT_IRQS:  return qatomic_read(&s->stat_irqs);
    case WSMBUS_REG_BAL_CAPS:   return s->bal_map ? wsm_bus_bal_caps(s) : 0;
    case WSMBUS_REG_BAL_STATUS: return s->bal_status;
    case WSMBUS_REG_BAL_PAGES:  return qatomic_read(&s->bal_pages);
    case WSMBUS_REG_BAL_NS:     return qatomic_read(&s->bal_ns);
    default:                    return 0;
    }
}

static uint64_t wsm_bus_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t v = wsm_bus_reg_read(opaque, addr & ~7ULL);

    if (size == 8) {
        return v;
    }
    return (addr & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

static void wsm_bus_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    WsmBusState *s = opaque;

    if (addr & 4) {
        if (addr == WSMBUS_REG_BAL_LIST + 4) {   /* high half of a 64-bit address written as two 32-bit stores */
            s->bal_list = (s->bal_list & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)val << 32);
        }
        return;
    }
    if (size == 4) {
        val = (uint32_t)val;
    }
    switch (addr) {
    case WSMBUS_REG_CTRL:
        qatomic_set(&s->ctrl, val & (WSMBUS_CTRL_ENABLE | WSMBUS_CTRL_IRQ_ENABLE));
        SetEvent(s->doorbell_ev);   /* let the host look at guest_state now */
        break;
    case WSMBUS_REG_DOORBELL:
        qatomic_inc(&s->stat_doorbells);
        SetEvent(s->doorbell_ev);   /* the channel number is a hint only: the pending bits in BAR1 say what changed */
        break;
    case WSMBUS_REG_BAL_LIST:
        s->bal_list = size == 4 ? (s->bal_list & ~0xFFFFFFFFull) | val : val;
        break;
    case WSMBUS_REG_BAL_CMD:
        wsm_bus_bal_cmd(s, val);
        break;
    case WSMBUS_REG_IRQ_STATUS:
        if (val & 1) {
            s->irq_status = 0;
            if (!msi_enabled(PCI_DEVICE(s))) {
                pci_set_irq(PCI_DEVICE(s), 0);
            }
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps wsm_bus_mmio_ops = {
    .read = wsm_bus_mmio_read,
    .write = wsm_bus_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

/* ---- lifecycle ---- */
static HANDLE wsm_bus_event(const char *name, const char *suffix, Error **errp)
{
    char full[256];
    HANDLE h;

    snprintf(full, sizeof(full), "Local\\WSM.Bus.%s.%s", name, suffix);
    h = CreateEventA(NULL, FALSE, FALSE, full);   /* auto-reset */
    if (!h) {
        error_setg(errp, "wsm-bus-pci: CreateEvent(%s) failed: %lu", full, (unsigned long)GetLastError());
    }
    return h;
}

static bool wsm_bus_valid_name(const char *n)
{
    if (!n || !*n || strlen(n) > 64) {
        return false;
    }
    for (; *n; n++) {
        if (!g_ascii_isalnum(*n) && *n != '-' && *n != '_' && *n != '.') {
            return false;
        }
    }
    return true;
}

static void wsm_bus_realize(PCIDevice *pdev, Error **errp)
{
    WsmBusState *s = WSM_BUS_PCI(pdev);
    Error *err = NULL;
    char full[256];

    if (!wsm_bus_valid_name(s->name)) {
        error_setg(errp, "wsm-bus-pci: name= is required (letters, digits, '-', '_', '.'; at most 64)");
        return;
    }
    if (s->size_mib < 1 || s->size_mib > 1024 || (s->size_mib & (s->size_mib - 1))) {
        error_setg(errp, "wsm-bus-pci: size= must be a power of two between 1 and 1024 (MiB)");
        return;
    }
    s->size = (uint64_t)s->size_mib * MiB;

    snprintf(full, sizeof(full), "Local\\WSM.Bus.%s.shm", s->name);
    s->section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(s->size >> 32),
                                    (DWORD)s->size, full);
    if (!s->section) {
        error_setg(errp, "wsm-bus-pci: CreateFileMapping(%s) failed: %lu", full, (unsigned long)GetLastError());
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        /* Another QEMU (or a stale host service from a crashed run) owns that name: sharing it would cross two VMs. */
        error_setg(errp, "wsm-bus-pci: %s already exists (another VM with the same name=?)", full);
        CloseHandle(s->section);
        s->section = NULL;
        return;
    }
    s->view = MapViewOfFile(s->section, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)s->size);
    if (!s->view) {
        error_setg(errp, "wsm-bus-pci: MapViewOfFile failed: %lu", (unsigned long)GetLastError());
        return;
    }
    /* A new section is zero filled: magic 0 = "no host yet", which is what the guest expects. */
    if (!(s->doorbell_ev = wsm_bus_event(s->name, "doorbell", errp)) || !(s->irq_ev = wsm_bus_event(s->name, "irq", errp))) {
        return;
    }
    s->quit_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!s->quit_ev) {
        error_setg(errp, "wsm-bus-pci: CreateEvent failed");
        return;
    }
    if (!wsm_bus_bal_init(s, errp)) {
        return;
    }

    pci_config_set_interrupt_pin(pdev->config, 1);
    if (s->use_msi && msi_init(pdev, 0, 1, true, false, &err)) {
        warn_reportf_err(err, "wsm-bus-pci: MSI unavailable, using INTx: ");
        err = NULL;
    }
    memory_region_init_io(&s->regs, OBJECT(s), &wsm_bus_mmio_ops, s, "wsm-bus-regs", 4 * KiB);
    memory_region_init_ram_ptr(&s->win, OBJECT(s), "wsm-bus-window", s->size, s->view);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->regs);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->win);

    qemu_thread_create(&s->irq_thread, "wsm-bus-irq", wsm_bus_irq_thread, s, QEMU_THREAD_JOINABLE);
    s->thread_started = true;
}

static void wsm_bus_exit(PCIDevice *pdev)
{
    WsmBusState *s = WSM_BUS_PCI(pdev);

    if (s->thread_started) {
        SetEvent(s->quit_ev);
        qemu_thread_join(&s->irq_thread);
        s->thread_started = false;
    }
    if (s->view) {
        /* tell a connected host service the guest is gone before the memory disappears under it */
        qatomic_set(&bus_hdr(s)->guest_state, WSMBUS_PEER_GONE);
        if (s->doorbell_ev) {
            SetEvent(s->doorbell_ev);
        }
    }
    wsm_bus_bal_reset(s);
    g_free(s->bal_map);
    s->bal_map = NULL;
    msi_uninit(pdev);
    /* The RAM MemoryRegion still points at the view until the object is finalized; the view is left mapped (the
       process is exiting: device_del is not supported for this device, see dc->hotpluggable below). */
}

static void wsm_bus_reset(DeviceState *dev)
{
    WsmBusState *s = WSM_BUS_PCI(dev);

    qatomic_set(&s->ctrl, 0);
    s->irq_status = 0;
    pci_set_irq(PCI_DEVICE(s), 0);
    wsm_bus_bal_reset(s);   /* the next macOS gets all of its RAM back */
    /* The shared memory belongs to the host service: it is NOT cleared. A guest reset only says "guest gone"; the
       guest driver writes a new guest_epoch when it starts again and the host closes whatever the old guest held. */
    if (s->view) {
        qatomic_set(&bus_hdr(s)->guest_state, WSMBUS_PEER_GONE);
        qatomic_set(&bus_hdr(s)->guest_want_irq, 0);
        SetEvent(s->doorbell_ev);
    }
}

static const Property wsm_bus_properties[] = {
    DEFINE_PROP_STRING("name", WsmBusState, name),
    DEFINE_PROP_UINT32("size", WsmBusState, size_mib, 64),
    DEFINE_PROP_BOOL("msi", WsmBusState, use_msi, true),
    DEFINE_PROP_STRING("balloon", WsmBusState, balloon),
};

static const VMStateDescription wsm_bus_vmstate = { .name = "wsm-bus-pci", .unmigratable = 1 };

static void wsm_bus_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = wsm_bus_realize;
    k->exit = wsm_bus_exit;
    k->vendor_id = WSMBUS_PCI_VENDOR;
    k->device_id = WSMBUS_PCI_DEVICE;
    k->revision = 0x02;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "WSM bus: shared-memory channels to the Windows host (audio, camera, HID) and the memory balloon";
    dc->vmsd = &wsm_bus_vmstate;
    dc->hotpluggable = false;
    device_class_set_props(dc, wsm_bus_properties);
    device_class_set_legacy_reset(dc, wsm_bus_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo wsm_bus_types[] = {
    {
        .name = TYPE_WSM_BUS_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(WsmBusState),
        .class_init = wsm_bus_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};
DEFINE_TYPES(wsm_bus_types)
