/*
 * wsm-fs-pci: shared-memory file-system transport (design A, docs/handoff-native-fs-kext.md).
 *
 * The guest kext (src/wsm-fs-client) puts FUSE requests into slots in a 128 MiB host-RAM BAR; this device serves them with
 * wsmfuse.dll (src/wsm-virtiofs: the FuseServer over a Windows folder) on worker threads, in parallel, and completes them in
 * the same shared memory. No virtqueues, no socket, no copy of the data through QEMU: the Windows file read lands directly in
 * the guest-visible response area. The wire contract is src/wsm-fs-kext/wsm_fs_proto.h (copied next to this file at build time).
 *
 * Build: copy this file and wsm_fs_proto.h to vendor/qemu/hw/virtio/ and add to hw/virtio/meson.build next to virtio-fs-wsm-pci.c:
 *     system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-fs-pci.c'))
 * Use:   -device wsm-fs-pci,dll=C:/path/wsmfuse.dll,root=C:/folder[,workers=4][,attr-ms=1000][,msi=on]
 *
 * Threads: one scanner (spins briefly while requests keep arriving or CTRL.HOST_POLL is set, otherwise sleeps on a condition
 * variable that DOORBELL signals, with a 1 ms safety timeout so a lost doorbell cannot stall the guest) and N workers.
 * Nothing but the BH that raises the interrupt needs the BQL. Windows hosts only (LoadLibrary).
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
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/aio.h"
#include "hw/core/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "migration/vmstate.h"
#include "wsm_fs_proto.h"

#define TYPE_WSM_FS_PCI "wsm-fs-pci"
OBJECT_DECLARE_SIMPLE_TYPE(WsmFsState, WSM_FS_PCI)

#define WSM_FS_ID  0x44534657ULL    /* 'WFSD' */
#define WSM_FS_MAX_WORKERS 16

struct WsmFsState {
    PCIDevice parent_obj;
    MemoryRegion regs;          /* BAR0 */
    MemoryRegion win;           /* BAR1 */
    char *dll, *root;
    uint32_t workers, attr_ms;
    bool use_msi;

    /* backend (wsmfuse.dll) */
    void *srv;
    void *(*fn_open)(const wchar_t *root, int read_only, double attr_timeout_s);
    size_t (*fn_handle)(void *srv, const uint8_t *req, size_t len, uint8_t *out, size_t cap);
    void (*fn_close)(void *srv);
    int (*fn_poll)(void *srv, uint8_t *out, int max);
    int64_t notify_last_ns;

    /* registers */
    uint64_t ctrl;              /* qatomic */
    uint64_t epoch;
    uint64_t irq_status;        /* BQL only */
    uint64_t stats_reqs, stats_busy_ns, stats_max_ns, stats_last_reqs;     /* qatomic */
    int64_t stats_last_print_ns;
    uint64_t op_n[64], op_ns[64], op_max[64];     /* per FUSE opcode (qatomic) */

    /* threads / queue */
    QemuMutex lock;
    QemuCond wake;              /* scanner: doorbell */
    QemuCond work;              /* workers: queue not empty */
    uint32_t queue[WSMFS_NSLOTS * 2];
    uint32_t q_head, q_tail, q_count;
    bool quit, doorbell;
    QemuThread scanner, worker[WSM_FS_MAX_WORKERS];
    uint32_t nworkers_started;
    bool scanner_started;
};

static uint8_t *slot_base(WsmFsState *s, uint32_t i)
{
    return (uint8_t *)memory_region_get_ram_ptr(&s->win) + WSMFS_SLOT_BASE + (size_t)i * WSMFS_SLOT_SIZE;
}

QEMU_BUILD_BUG_ON(sizeof(struct wsmfs_notify) != 128);
QEMU_BUILD_BUG_ON(sizeof(struct wsmfs_notify_ring) > 4096 - WSMFS_NOTIFY_OFF);

static struct wsmfs_notify_ring *wsm_fs_ring(WsmFsState *s)
{
    return (struct wsmfs_notify_ring *)((uint8_t *)memory_region_get_ram_ptr(&s->win) + WSMFS_NOTIFY_OFF);
}

/* host -> guest invalidations: drain the backend's queue into the shared ring (producer side of the ring in wsm_fs_proto.h) */
static void wsm_fs_pump_notify(WsmFsState *s)
{
    struct wsmfs_notify_ring *r = wsm_fs_ring(s);
    uint8_t buf[WSMFS_NOTIFY_ENTRIES * sizeof(struct wsmfs_notify)];
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    uint32_t head, tail, freen;
    int n;

    if (!s->fn_poll || !s->srv || now - s->notify_last_ns < 100000) {
        return;
    }
    s->notify_last_ns = now;
    head = r->head;
    tail = qatomic_load_acquire(&r->tail);
    freen = WSMFS_NOTIFY_ENTRIES - (head - tail);
    if (freen == 0 || freen > WSMFS_NOTIFY_ENTRIES) {
        return;                     /* ring full (or a corrupt tail): entries stay queued in the backend, which flags overflow itself */
    }
    n = s->fn_poll(s->srv, buf, (int)freen);
    for (int i = 0; i < n; i++) {
        memcpy(&r->entries[(head + i) % WSMFS_NOTIFY_ENTRIES], buf + (size_t)i * sizeof(struct wsmfs_notify), sizeof(struct wsmfs_notify));
    }
    if (n > 0) {
        smp_wmb();
        qatomic_store_release(&r->head, head + n);
    }
}

static bool wsm_fs_msi(WsmFsState *s) { return msi_enabled(PCI_DEVICE(s)); }

/* ---- interrupt (main loop thread, BQL held) ---- */
static void wsm_fs_raise_bh(void *opaque)
{
    WsmFsState *s = opaque;
    PCIDevice *pdev = PCI_DEVICE(s);

    s->irq_status = 1;
    if (wsm_fs_msi(s)) {
        msi_notify(pdev, 0);
    } else {
        pci_set_irq(pdev, 1);
    }
}

/* ---- serving ---- */
static void wsm_fs_serve(WsmFsState *s, uint32_t i)
{
    uint8_t *base = slot_base(s, i);
    struct wsmfs_slot_hdr *h = (struct wsmfs_slot_hdr *)base;
    uint32_t req_len = h->req_len, cap = h->rsp_cap;
    uint8_t *req = base + WSMFS_REQ_OFF, *rsp = base + WSMFS_RSP_OFF;
    size_t got = 0;
    int64_t t0 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);

    if (req_len > WSMFS_REQ_MAX) {
        req_len = 0;
    }
    if (cap > WSMFS_RSP_MAX) {
        cap = WSMFS_RSP_MAX;
    }
    if (s->srv && req_len >= 16) {
        got = s->fn_handle(s->srv, req, req_len, rsp, cap);
        if (got == (size_t)-1) {
            struct { uint32_t len; int32_t error; uint64_t unique; } e = { 16, -5, 0 };
            memcpy(&e.unique, req + 8, 8);
            got = MIN(cap, sizeof(e));
            memcpy(rsp, &e, got);
        }
    }
    h->rsp_len = (uint32_t)got;
    {
        int64_t dt = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
        uint32_t op = 0;
        if (req_len >= 8) { memcpy(&op, req + 4, 4); }
        if (op < 64) { qatomic_add(&s->op_n[op], 1); qatomic_add(&s->op_ns[op], dt); if (dt > (int64_t)qatomic_read(&s->op_max[op])) { qatomic_set(&s->op_max[op], dt); } }
        qatomic_add(&s->stats_reqs, 1);
        qatomic_add(&s->stats_busy_ns, dt);
        if (dt > qatomic_read(&s->stats_max_ns)) {
            qatomic_set(&s->stats_max_ns, dt);
        }
    }
    qatomic_store_release(&h->state, WSMFS_SLOT_DONE);
    smp_mb();                                   /* DONE is visible before we look at WANT_IRQ (handshake in wsm_fs_proto.h) */
    {
        uint64_t ctrl = qatomic_read(&s->ctrl);
        if ((ctrl & WSMFS_CTRL_IRQ_ON_COMPLETE) &&
            (!(ctrl & WSMFS_CTRL_IRQ_IF_WANTED) || (qatomic_read(&h->flags) & WSMFS_SLOT_F_WANT_IRQ))) {
            aio_bh_schedule_oneshot(qemu_get_aio_context(), wsm_fs_raise_bh, s);
        }
    }
}

static void *wsm_fs_worker(void *opaque)
{
    WsmFsState *s = opaque;

    qemu_mutex_lock(&s->lock);
    for (;;) {
        while (!s->quit && s->q_count == 0) {
            qemu_cond_wait(&s->work, &s->lock);
        }
        if (s->quit) {
            break;
        }
        uint32_t i = s->queue[s->q_head];
        s->q_head = (s->q_head + 1) % ARRAY_SIZE(s->queue);
        s->q_count--;
        qemu_mutex_unlock(&s->lock);
        wsm_fs_serve(s, i);
        qemu_mutex_lock(&s->lock);
    }
    qemu_mutex_unlock(&s->lock);
    return NULL;
}

static void wsm_fs_enqueue(WsmFsState *s, uint32_t i)
{
    qemu_mutex_lock(&s->lock);
    s->queue[s->q_tail] = i;
    s->q_tail = (s->q_tail + 1) % ARRAY_SIZE(s->queue);
    s->q_count++;
    qemu_cond_signal(&s->work);
    qemu_mutex_unlock(&s->lock);
}

static void *wsm_fs_scanner(void *opaque)
{
    WsmFsState *s = opaque;
    int64_t last_active = 0;

    for (;;) {
        bool any = false;
        int64_t first = -1;
        wsm_fs_pump_notify(s);
        uint64_t ctrl = qatomic_read(&s->ctrl);

        if (qatomic_read(&s->quit)) {
            break;
        }
        if (ctrl & WSMFS_CTRL_ENABLE) {
            for (uint32_t i = 0; i < WSMFS_NSLOTS; i++) {
                struct wsmfs_slot_hdr *h = (struct wsmfs_slot_hdr *)slot_base(s, i);

                if (qatomic_load_acquire(&h->state) == WSMFS_SLOT_SUBMITTED &&
                    qatomic_cmpxchg(&h->state, WSMFS_SLOT_SUBMITTED, WSMFS_SLOT_BUSY) == WSMFS_SLOT_SUBMITTED) {
                    if (first < 0) {
                        first = i;              /* served by this thread itself: no queue, no thread wake-up */
                    } else {
                        wsm_fs_enqueue(s, i);
                    }
                    any = true;
                }
            }
        }
        if (first >= 0) {
            wsm_fs_serve(s, (uint32_t)first);
        }
        if (any) {
            last_active = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
            int64_t now = last_active;
            if (now - s->stats_last_print_ns > 3000000000LL) {
                uint64_t n = qatomic_read(&s->stats_reqs);
                if (n != s->stats_last_reqs) {
                    fprintf(stderr, "wsm-fs: %" PRIu64 " requests total, backend avg %" PRIu64 " us, max %" PRIu64 " us\n", n,
                            qatomic_read(&s->stats_busy_ns) / n / 1000, qatomic_read(&s->stats_max_ns) / 1000);
                    for (int o = 0; o < 64; o++) {
                        uint64_t c = qatomic_read(&s->op_n[o]);
                        if (c) {
                            fprintf(stderr, "  op %2d: %7" PRIu64 " reqs  avg %6" PRIu64 " us  max %7" PRIu64 " us\n", o, c, qatomic_read(&s->op_ns[o]) / c / 1000, qatomic_read(&s->op_max[o]) / 1000);
                        }
                    }
                    s->stats_last_reqs = n;
                }
                s->stats_last_print_ns = now;
            }
            continue;
        }
        if ((ctrl & WSMFS_CTRL_HOST_POLL) &&
            qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - last_active < 2 * 1000 * 1000) {
            cpu_relax();
            continue;
        }
        qemu_mutex_lock(&s->lock);
        if (!s->doorbell && !s->quit) {
            qemu_cond_timedwait(&s->wake, &s->lock, 1);
        }
        s->doorbell = false;
        qemu_mutex_unlock(&s->lock);
    }
    return NULL;
}

/* ---- registers (BAR0) ---- */
static uint64_t wsm_fs_reg_read(WsmFsState *s, hwaddr reg)
{
    switch (reg) {
    case WSMFS_REG_ID:         return WSM_FS_ID | (1ULL << 32);
    case WSMFS_REG_CTRL:       return qatomic_read(&s->ctrl);
    case WSMFS_REG_IRQ_STATUS: return s->irq_status;
    case WSMFS_REG_NSLOTS:     return WSMFS_NSLOTS;
    case WSMFS_REG_SLOT_SIZE:  return WSMFS_SLOT_SIZE;
    case WSMFS_REG_SLOT_BASE:  return WSMFS_SLOT_BASE;
    case WSMFS_REG_EPOCH:      return s->epoch;
    case WSMFS_REG_STATS_REQS: return qatomic_read(&s->stats_reqs);
    case WSMFS_REG_STATS_BUSY: return qatomic_read(&s->stats_busy_ns);
    default:                   return 0;
    }
}

static uint64_t wsm_fs_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t v = wsm_fs_reg_read(opaque, addr & ~7ULL);

    if (size == 8) {
        return v;
    }
    return (addr & 4) ? (uint32_t)(v >> 32) : (uint32_t)v;
}

static void wsm_fs_mmio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    WsmFsState *s = opaque;

    if (addr & 4) {
        return;
    }
    if (size == 4) {
        val = (uint32_t)val;
    }
    switch (addr) {
    case WSMFS_REG_CTRL:
        qatomic_set(&s->ctrl, val & (WSMFS_CTRL_ENABLE | WSMFS_CTRL_IRQ_ON_COMPLETE | WSMFS_CTRL_HOST_POLL | WSMFS_CTRL_IRQ_IF_WANTED));
        qemu_mutex_lock(&s->lock);   /* wake the scanner so a new mode takes effect now */
        s->doorbell = true;
        qemu_cond_signal(&s->wake);
        qemu_mutex_unlock(&s->lock);
        break;
    case WSMFS_REG_DOORBELL:
        qemu_mutex_lock(&s->lock);
        s->doorbell = true;
        qemu_cond_signal(&s->wake);
        qemu_mutex_unlock(&s->lock);
        break;
    case WSMFS_REG_IRQ_STATUS:
        if (val & 1) {
            s->irq_status = 0;
            if (!wsm_fs_msi(s)) {
                pci_set_irq(PCI_DEVICE(s), 0);
            }
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps wsm_fs_mmio_ops = {
    .read = wsm_fs_mmio_read,
    .write = wsm_fs_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

/* ---- lifecycle ---- */
static void wsm_fs_realize(PCIDevice *pdev, Error **errp)
{
    WsmFsState *s = WSM_FS_PCI(pdev);
    Error *err = NULL;
    wchar_t wroot[MAX_PATH];
    HMODULE mod;

    if (!s->dll || !s->root) {
        error_setg(errp, "wsm-fs-pci: dll= and root= are required");
        return;
    }
    mod = LoadLibraryA(s->dll);
    if (!mod) {
        error_setg(errp, "wsm-fs-pci: cannot load %s", s->dll);
        return;
    }
    s->fn_open = (void *)GetProcAddress(mod, "wsmfuse_open");
    s->fn_handle = (void *)GetProcAddress(mod, "wsmfuse_handle");
    s->fn_close = (void *)GetProcAddress(mod, "wsmfuse_close");
    s->fn_poll = (void *)GetProcAddress(mod, "wsmfuse_poll_inval");   /* optional: older DLLs have no invalidations */
    if (!s->fn_open || !s->fn_handle || !s->fn_close ||
        !MultiByteToWideChar(CP_UTF8, 0, s->root, -1, wroot, MAX_PATH) ||
        !(s->srv = s->fn_open(wroot, 0, s->attr_ms / 1000.0))) {
        error_setg(errp, "wsm-fs-pci: %s did not open %s", s->dll, s->root);
        return;
    }

    pci_config_set_interrupt_pin(pdev->config, 1);
    if (s->use_msi && msi_init(pdev, 0, 1, true, false, &err)) {
        warn_reportf_err(err, "wsm-fs-pci: MSI unavailable, using INTx: ");
        err = NULL;
    }
    memory_region_init_io(&s->regs, OBJECT(s), &wsm_fs_mmio_ops, s, "wsm-fs-regs", 4 * KiB);
    if (!memory_region_init_ram(&s->win, OBJECT(s), "wsm-fs-window", WSMFS_BAR1_SIZE, errp)) {
        return;
    }
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->regs);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH, &s->win);

    wsm_fs_ring(s)->epoch = 1;
    qemu_mutex_init(&s->lock);
    qemu_cond_init(&s->wake);
    qemu_cond_init(&s->work);
    s->epoch = 1;
    if (s->workers < 1) {
        s->workers = 1;
    }
    if (s->workers > WSM_FS_MAX_WORKERS) {
        s->workers = WSM_FS_MAX_WORKERS;
    }
    for (uint32_t i = 0; i < s->workers; i++) {
        qemu_thread_create(&s->worker[i], "wsm-fs-worker", wsm_fs_worker, s, QEMU_THREAD_JOINABLE);
        s->nworkers_started++;
    }
    qemu_thread_create(&s->scanner, "wsm-fs-scan", wsm_fs_scanner, s, QEMU_THREAD_JOINABLE);
    s->scanner_started = true;
}

static void wsm_fs_exit(PCIDevice *pdev)
{
    WsmFsState *s = WSM_FS_PCI(pdev);

    if (s->scanner_started) {
        qemu_mutex_lock(&s->lock);
        qatomic_set(&s->quit, true);
        qemu_cond_broadcast(&s->wake);
        qemu_cond_broadcast(&s->work);
        qemu_mutex_unlock(&s->lock);
        qemu_thread_join(&s->scanner);
        for (uint32_t i = 0; i < s->nworkers_started; i++) {
            qemu_thread_join(&s->worker[i]);
        }
        qemu_cond_destroy(&s->wake);
        qemu_cond_destroy(&s->work);
        qemu_mutex_destroy(&s->lock);
        s->scanner_started = false;
    }
    if (s->srv) {
        s->fn_close(s->srv);
        s->srv = NULL;
    }
    msi_uninit(pdev);
}

static void wsm_fs_reset(DeviceState *dev)
{
    WsmFsState *s = WSM_FS_PCI(dev);

    qatomic_set(&s->ctrl, 0);
    s->irq_status = 0;
    pci_set_irq(PCI_DEVICE(s), 0);
    s->epoch++;
    {
        struct wsmfs_notify_ring *r = wsm_fs_ring(s);
        memset(r, 0, sizeof(*r));
        r->epoch = (uint32_t)s->epoch;
    }
    if (s->scanner_started) {
        qemu_mutex_lock(&s->lock);
        s->q_head = s->q_tail = s->q_count = 0;
        qemu_mutex_unlock(&s->lock);
    }
    for (uint32_t i = 0; i < WSMFS_NSLOTS; i++) {
        struct wsmfs_slot_hdr *h = (struct wsmfs_slot_hdr *)slot_base(s, i);
        qatomic_set(&h->state, WSMFS_SLOT_FREE);
    }
}

static const Property wsm_fs_properties[] = {
    DEFINE_PROP_STRING("dll", WsmFsState, dll),
    DEFINE_PROP_STRING("root", WsmFsState, root),
    DEFINE_PROP_UINT32("workers", WsmFsState, workers, 4),
    DEFINE_PROP_UINT32("attr-ms", WsmFsState, attr_ms, 1000),
    DEFINE_PROP_BOOL("msi", WsmFsState, use_msi, true),
};

static const VMStateDescription wsm_fs_vmstate = { .name = "wsm-fs-pci", .unmigratable = 1 };

static void wsm_fs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = wsm_fs_realize;
    k->exit = wsm_fs_exit;
    k->vendor_id = WSMFS_PCI_VENDOR;
    k->device_id = WSMFS_PCI_DEVICE;
    k->revision = 0x01;
    k->class_id = PCI_CLASS_OTHERS;
    dc->desc = "WSM shared-memory file-system transport";
    dc->vmsd = &wsm_fs_vmstate;
    device_class_set_props(dc, wsm_fs_properties);
    device_class_set_legacy_reset(dc, wsm_fs_reset);
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
}

static const TypeInfo wsm_fs_types[] = {
    {
        .name = TYPE_WSM_FS_PCI,
        .parent = TYPE_PCI_DEVICE,
        .instance_size = sizeof(WsmFsState),
        .class_init = wsm_fs_class_init,
        .interfaces = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    },
};
DEFINE_TYPES(wsm_fs_types)
