/*
 * wsm-probe-pci: a measurement-only PCI device for experiments 2 and 3 of the native macOS file-system plan
 * (docs/handoff-native-fs-kext.md, section 6). Guest driver: src/wsm-probe-kext/ (WsmProbe.kext).
 * Windows x86-64 host, GPLv2-or-later like QEMU.
 *
 * PCI 1234:5746, class PCI_CLASS_OTHERS. Deliberately NOT vendor 0x1af4: macOS's AppleVirtIOPCITransport claims every
 * 1af4 function. Conventional PCI function (works on q35 root bus or a pcie-root-port alike).
 *
 * Build: copy this file to vendor/qemu/hw/virtio/ and add to vendor/qemu/hw/virtio/meson.build, next to the
 * virtio-fs-wsm-pci.c line:
 *     system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-probe-pci.c'))
 * (CONFIG_VIRTIO_PCI implies CONFIG_PCI; hw/virtio is only used because virtio-fs-wsm-pci.c lives there.)
 * Use:   -device wsm-probe-pci[,msi=on|off]      (the guest kext matches IOPCIPrimaryMatch 0x57461234)
 *
 * Resources (all registers 64-bit little endian; a 32-bit access at +0 reads/writes the low half, at +4 reads the
 * high half and ignores writes):
 *   BAR0  4 KiB MMIO registers
 *     0x00 DOORBELL   W: seq. The device copies seq to RSP_SEQ (0x08) and to BAR1+128 (DB_RSP), then, if CTRL.bit1,
 *                     raises the interrupt. Synchronous: done before the guest's MMIO write retires.
 *     0x08 RSP_SEQ    R: last doorbell seq echoed.
 *     0x10 CTRL       RW: bit0 = run the host polling thread (echo BAR1[0] -> BAR1[64]), bit1 = interrupt on doorbell.
 *     0x18 IRQ_ACK    W: 1 = deassert INTx / clear IRQ status. R: IRQ status (1 = raised and not acked).
 *     0x20 FILL       W: n (bytes, <= 64 MiB). Host fills BAR2[0..n) with byte i = (i*7+3)&0xff, then FILL_DONE = 1.
 *     0x28 FILL_DONE  R: 1 once the last FILL completed (cleared at the start of each FILL). Synchronous today.
 *     0x30 ID         R: 0x57465052 ('WFPR') | version << 32 (version 1).
 *     0x38 POLL_ECHOS R: number of echoes the polling thread made.            0x40 DOORBELLS R: doorbells seen.
 *     0x48 IRQ_MODE   R: 1 = MSI enabled by the guest, 0 = legacy INTx (pin A).
 *   BAR1  4 KiB RAM page (guest-visible host RAM, no exit on access): poll ring.
 *     +0   REQ_SEQ  (guest writes)   +64  RSP_SEQ (polling thread writes REQ_SEQ back)   +128 DB_RSP (doorbell echo)
 *   BAR2  64 MiB 64-bit prefetchable RAM (bulk-path test; occupies BAR2+BAR3).
 *
 * Interrupt: an MSI capability (1 vector, 64-bit) is offered when the platform supports MSI (msi_nonbroken; true on
 * x86 with an APIC). When the guest enables MSI the device uses msi_notify (edge, no ack needed); otherwise it falls
 * back to legacy INTx pin A, level-triggered, asserted until IRQ_ACK. msi=off forces INTx.
 *
 * Polling thread: created at realize, parked on a condition variable while CTRL.bit0 is clear; while set it spins
 * (cpu_relax) reading BAR1[0] and copies it to BAR1[64] when they differ. It never touches device registers, so it does
 * not need the BQL. Stopped (CTRL cleared) on reset and joined on unrealize. Host is x86-64 (little endian, TSO);
 * the qatomic/smp_mb calls document and enforce the ordering anyway.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/atomic.h"
#include "qemu/processor.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "migration/vmstate.h"

#define TYPE_WSM_PROBE_PCI "wsm-probe-pci"
OBJECT_DECLARE_SIMPLE_TYPE(WsmProbeState, WSM_PROBE_PCI)

#define WSM_PROBE_VENDOR   0x1234
#define WSM_PROBE_DEVICE   0x5746
#define WSM_PROBE_ID       0x57465052ULL   /* 'WFPR' */
#define WSM_PROBE_VERSION  1ULL
#define WSM_PROBE_BULK     (64 * MiB)

enum {
    R_DOORBELL = 0x00, R_RSP_SEQ = 0x08, R_CTRL = 0x10, R_IRQ_ACK = 0x18, R_FILL = 0x20, R_FILL_DONE = 0x28,
    R_ID = 0x30, R_POLL_ECHOS = 0x38, R_DOORBELLS = 0x40, R_IRQ_MODE = 0x48,
};
enum { RING_REQ = 0, RING_RSP = 64, RING_DB_RSP = 128 };
enum { CTRL_POLL = 1u << 0, CTRL_IRQ = 1u << 1 };

struct WsmProbeState {
    PCIDevice parent_obj;
    MemoryRegion regs;      /* BAR0 */
    MemoryRegion ring;      /* BAR1 */
    MemoryRegion bulk;      /* BAR2 */
    bool use_msi;           /* property */

    uint64_t rsp_seq, ctrl, fill_done, doorbells;
    bool irq_raised;

    QemuThread thread;
    QemuMutex lock;
    QemuCond cond;
    bool thread_started;
    bool polling;           /* qatomic: CTRL.bit0 mirror read by the thread */
    bool quit;              /* qatomic */
    uint64_t poll_echos;    /* qatomic */
};

static uint64_t *ring_u64(WsmProbeState *s, unsigned off)
{
    return (uint64_t *)((uint8_t *)memory_region_get_ram_ptr(&s->ring) + off);
}

static void *wsm_probe_poll_thread(void *opaque)
{
    WsmProbeState *s = opaque;
    uint64_t *req = ring_u64(s, RING_REQ);
    uint64_t *rsp = ring_u64(s, RING_RSP);

    qemu_mutex_lock(&s->lock);
    for (;;) {
        while (!s->quit && !s->polling) {
            qemu_cond_wait(&s->cond, &s->lock);
        }
        if (s->quit) {
            break;
        }
        qemu_mutex_unlock(&s->lock);
        while (qatomic_read(&s->polling) && !qatomic_read(&s->quit)) {
            uint64_t r = qatomic_read(req);
            smp_mb();       /* read REQ before writing RSP; the guest reads data only after it sees RSP */
            if (r != qatomic_read(rsp)) {
                qatomic_set(rsp, r);
                smp_mb();
                qatomic_inc(&s->poll_echos);
            } else {
                cpu_relax();
            }
        }
        qemu_mutex_lock(&s->lock);
    }
    qemu_mutex_unlock(&s->lock);
    return NULL;
}

static void wsm_probe_set_polling(WsmProbeState *s, bool on)
{
    qemu_mutex_lock(&s->lock);
    qatomic_set(&s->polling, on);
    qemu_cond_signal(&s->cond);
    qemu_mutex_unlock(&s->lock);
}

static bool wsm_probe_msi(WsmProbeState *s)
{
    return msi_enabled(PCI_DEVICE(s));
}

static void wsm_probe_raise(WsmProbeState *s)
{
    PCIDevice *pdev = PCI_DEVICE(s);

    s->irq_raised = true;
    if (wsm_probe_msi(s)) {
        msi_notify(pdev, 0);
    } else {
        pci_set_irq(pdev, 1);
    }
}

static void wsm_probe_ack(WsmProbeState *s)
{
    s->irq_raised = false;
    if (!wsm_probe_msi(s)) {
        pci_set_irq(PCI_DEVICE(s), 0);
    }
}

static void wsm_probe_fill(WsmProbeState *s, uint64_t n)
{
    uint8_t *p = memory_region_get_ram_ptr(&s->bulk);

    s->fill_done = 0;
    if (n > WSM_PROBE_BULK) {
        n = WSM_PROBE_BULK;
    }
    for (uint64_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(i * 7 + 3);
    }
    smp_wmb();
    s->fill_done = 1;
}

static uint64_t wsm_probe_reg_read(WsmProbeState *s, hwaddr reg)
{
    switch (reg) {
    case R_RSP_SEQ:    return s->rsp_seq;
    case R_CTRL:       return s->ctrl;
    case R_IRQ_ACK:    return s->irq_raised;
    case R_FILL_DONE:  return s->fill_done;
    case R_ID:         return WSM_PROBE_ID | (WSM_PROBE_VERSION << 32);
    case R_POLL_ECHOS: return qatomic_read(&s->poll_echos);
    case R_DOORBELLS:  return s->doorbells;
    case R_IRQ_MODE:   return wsm_probe_msi(s) ? 1 : 0;
    default:           return 0;
    }
}

static uint64_t wsm_probe_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    WsmProbeState *s = opaque;
    uint64_t v = wsm_probe_reg_read(s, addr & ~7ULL);

    if (size == 8) {
        return v;
    }
    return (addr & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

static void wsm_probe_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    WsmProbeState *s = opaque;

    if (addr & 4) {
        return;     /* high half of a 64-bit register: ignored */
    }
    if (size == 4) {
        val = (uint32_t)val;
    }
    switch (addr) {
    case R_DOORBELL:
        s->doorbells++;
        s->rsp_seq = val;
        qatomic_set(ring_u64(s, RING_DB_RSP), cpu_to_le64(val));
        smp_mb();
        if (s->ctrl & CTRL_IRQ) {
            wsm_probe_raise(s);
        }
        break;
    case R_CTRL:
        s->ctrl = val & (CTRL_POLL | CTRL_IRQ);
        if (!!(s->ctrl & CTRL_POLL) != qatomic_read(&s->polling)) {
            wsm_probe_set_polling(s, s->ctrl & CTRL_POLL);
        }
        break;
    case R_IRQ_ACK:
        if (val & 1) {
            wsm_probe_ack(s);
        }
        break;
    case R_FILL:
        wsm_probe_fill(s, val);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps wsm_probe_mmio_ops = {
    .read = wsm_probe_mmio_read,
    .write = wsm_probe_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static void wsm_probe_realize(PCIDevice *pdev, Error **errp)
{
    WsmProbeState *s = WSM_PROBE_PCI(pdev);
    Error *err = NULL;

    pci_config_set_interrupt_pin(pdev->config, 1);
    if (s->use_msi && msi_init(pdev, 0, 1, true, false, &err)) {
        /* -ENOTSUP when the platform has no working MSI: legacy INTx still works */
        warn_reportf_err(err, "wsm-probe-pci: MSI unavailable, using INTx: ");
        err = NULL;
    }

    memory_region_init_io(&s->regs, OBJECT(s), &wsm_probe_mmio_ops, s, "wsm-probe-regs", 4 * KiB);
    if (!memory_region_init_ram(&s->ring, OBJECT(s), "wsm-probe-ring", 4 * KiB, errp)) {
        return;
    }
    if (!memory_region_init_ram(&s->bulk, OBJECT(s), "wsm-probe-bulk", WSM_PROBE_BULK, errp)) {
        return;
    }
    memset(memory_region_get_ram_ptr(&s->ring), 0, 4 * KiB);

    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->regs);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->ring);
    pci_register_bar(pdev, 2, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->bulk);

    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->cond);
    s->polling = false;
    s->quit = false;
    qemu_thread_create(&s->thread, "wsm-probe-poll", wsm_probe_poll_thread, s, QEMU_THREAD_JOINABLE);
    s->thread_started = true;
}

static void wsm_probe_unrealize(PCIDevice *pdev)
{
    WsmProbeState *s = WSM_PROBE_PCI(pdev);

    if (s->thread_started) {
        qemu_mutex_lock(&s->lock);
        qatomic_set(&s->quit, true);
        qatomic_set(&s->polling, false);
        qemu_cond_signal(&s->cond);
        qemu_mutex_unlock(&s->lock);
        qemu_thread_join(&s->thread);
        s->thread_started = false;
        qemu_cond_destroy(&s->cond);
        qemu_mutex_destroy(&s->lock);
    }
    msi_uninit(pdev);
}

static void wsm_probe_reset(DeviceState *dev)
{
    WsmProbeState *s = WSM_PROBE_PCI(dev);

    if (s->thread_started) {
        wsm_probe_set_polling(s, false);
    }
    s->ctrl = 0;
    s->rsp_seq = 0;
    s->fill_done = 0;
    s->doorbells = 0;
    qatomic_set(&s->poll_echos, 0);
    s->irq_raised = false;
    pci_set_irq(PCI_DEVICE(s), 0);
    memset(memory_region_get_ram_ptr(&s->ring), 0, 4 * KiB);
}

static const Property wsm_probe_properties[] = {
    DEFINE_PROP_BOOL("msi", WsmProbeState, use_msi, true),
};

static const VMStateDescription wsm_probe_vmstate = { .name = "wsm-probe-pci", .unmigratable = 1 };

static void wsm_probe_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = wsm_probe_realize;
    k->exit = wsm_probe_unrealize;
    k->vendor_id = WSM_PROBE_VENDOR;
    k->device_id = WSM_PROBE_DEVICE;
    k->revision = 0x01;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "WSM round-trip / bulk-path probe (measurement only)";
    dc->vmsd = &wsm_probe_vmstate;
    device_class_set_props(dc, wsm_probe_properties);
    device_class_set_legacy_reset(dc, wsm_probe_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo wsm_probe_types[] = {
    {
        .name = TYPE_WSM_PROBE_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(WsmProbeState),
        .class_init = wsm_probe_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};
DEFINE_TYPES(wsm_probe_types)
