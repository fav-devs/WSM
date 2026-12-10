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
 * Usage:  -device wsm-bus-pci,name=<vm id>[,size=64][,msi=on]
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
    k->revision = 0x01;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "WSM bus: shared-memory channels to the Windows host (audio, camera, HID)";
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
