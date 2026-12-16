/*
 * virtio-fs-wsm-pci: a virtio-fs device (virtio id 26, PCI 1af4:105a) whose FUSE requests are
 * forwarded over a chardev to wsm-virtiofsd on the Windows host (design F, docs/native-storage.md).
 * macOS 26's AppleVirtIOFS matches this device and virtiofs.util auto-mounts its tag.
 *
 * UNBUILT: written against QEMU 10/11 APIs from memory of hw/virtio/vhost-user-fs*.c; it has not been
 * compiled yet (see README.md in this directory). Windows x86-64 host, GPLv2-or-later like QEMU.
 *
 * Frame protocol on the chardev, both directions: le32 length (of what follows) | le32 tag | bytes.
 * QEMU -> daemon: the FUSE request exactly as the guest wrote it; daemon -> QEMU: the FUSE reply
 * (out header + payload) for that tag. FORGET / BATCH_FORGET / INTERRUPT have no reply: completed here.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "qemu/cutils.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-bus.h"
#include "hw/virtio/virtio-pci.h"
#include "chardev/char-fe.h"
#include "migration/vmstate.h"
#include "standard-headers/linux/virtio_ids.h"

#define TYPE_VIRTIO_FS_WSM "virtio-fs-wsm-device"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOFsWsm, VIRTIO_FS_WSM)

#define FUSE_FORGET 2
#define FUSE_INTERRUPT 36
#define FUSE_BATCH_FORGET 42
#define WSM_FS_MAX_FRAME (8u << 20)

typedef struct QEMU_PACKED { char tag[36]; uint32_t num_request_queues; uint32_t notify_buf_size; } WsmFsConfig;

struct VirtIOFsWsm {
    VirtIODevice parent_obj;
    char *tag;
    uint16_t num_request_queues;
    uint16_t queue_size;
    CharFrontend chr;
    VirtQueue *hiprio;
    VirtQueue **req;
    GHashTable *pending;        /* tag -> PendingReq* */
    uint32_t next_tag;
    uint8_t *rx;                /* reply reassembly */
    size_t rx_len, rx_cap;
    /* In-process mode (dll= and root= set): the FUSE server is wsmfuse.dll, called directly. */
    char *dll, *root;
    void *srv;
    void *(*fn_open)(const wchar_t *root, int read_only, double attr_timeout_s);
    size_t (*fn_handle)(void *srv, const uint8_t *req, size_t len, uint8_t *out, size_t cap);
    void (*fn_close)(void *srv);
};

typedef struct { VirtIOFsWsm *fs; VirtQueue *vq; VirtQueueElement *elem; } PendingReq;

static void wsm_fs_complete(PendingReq *p, const void *reply, size_t len)
{
    size_t out_cap = iov_size(p->elem->in_sg, p->elem->in_num);
    size_t n = MIN(len, out_cap);
    if (n) {
        iov_from_buf(p->elem->in_sg, p->elem->in_num, 0, reply, n);
    }
    virtqueue_push(p->vq, p->elem, n);
    virtio_notify(VIRTIO_DEVICE(p->fs), p->vq);
    g_free(p->elem);
    g_free(p);
}

static void wsm_fs_fail(PendingReq *p, uint64_t unique, int err)
{
    struct { uint32_t len; int32_t error; uint64_t unique; } h = { sizeof(h), -err, unique };
    wsm_fs_complete(p, &h, sizeof(h));
}

static void wsm_fs_handle_inproc(VirtIOFsWsm *s, VirtQueue *vq)
{
    VirtQueueElement *elem;

    while ((elem = virtqueue_pop(vq, sizeof(VirtQueueElement)))) {
        size_t n = iov_size(elem->out_sg, elem->out_num);
        size_t cap = iov_size(elem->in_sg, elem->in_num);
        uint8_t *req = g_malloc(n + 1);
        uint8_t *rep = g_malloc(cap + 1);
        size_t got;

        iov_to_buf(elem->out_sg, elem->out_num, 0, req, n);
        got = s->fn_handle(s->srv, req, n, rep, cap);
        if (got == (size_t)-1) {
            struct { uint32_t len; int32_t error; uint64_t unique; } h = { sizeof(h), -5, n >= 16 ? ldq_le_p(req + 8) : 0 };
            memcpy(rep, &h, sizeof(h));
            got = MIN(cap, sizeof(h));
        }
        if (got) {
            iov_from_buf(elem->in_sg, elem->in_num, 0, rep, got);
        }
        virtqueue_push(vq, elem, got);
        virtio_notify(VIRTIO_DEVICE(s), vq);
        g_free(elem); g_free(req); g_free(rep);
    }
}

static void wsm_fs_handle_queue(VirtIODevice *vdev, VirtQueue *vq)
{
    VirtIOFsWsm *s = VIRTIO_FS_WSM(vdev);
    VirtQueueElement *elem;

    if (s->srv) {
        wsm_fs_handle_inproc(s, vq);
        return;
    }

    while ((elem = virtqueue_pop(vq, sizeof(VirtQueueElement)))) {
        size_t n = iov_size(elem->out_sg, elem->out_num);
        PendingReq *p = g_new0(PendingReq, 1);
        uint8_t *frame = g_malloc(8 + n);
        uint32_t opcode = 0;
        uint64_t unique = 0;
        uint32_t tag = s->next_tag++;

        p->fs = s; p->vq = vq; p->elem = elem;
        iov_to_buf(elem->out_sg, elem->out_num, 0, frame + 8, n);
        if (n >= 16) {
            opcode = ldl_le_p(frame + 8 + 4);
            unique = ldq_le_p(frame + 8 + 8);
        }
        stl_le_p(frame, n + 4);
        stl_le_p(frame + 4, tag);

        if (!qemu_chr_fe_backend_connected(&s->chr)) {
            wsm_fs_fail(p, unique, 5 /* EIO */);
        } else if (opcode == FUSE_FORGET || opcode == FUSE_BATCH_FORGET || opcode == FUSE_INTERRUPT) {
            qemu_chr_fe_write_all(&s->chr, frame, 8 + n);
            virtqueue_push(vq, elem, 0);       /* no reply travels back */
            virtio_notify(vdev, vq);
            g_free(elem); g_free(p);
        } else if (qemu_chr_fe_write_all(&s->chr, frame, 8 + n) != (int)(8 + n)) {
            wsm_fs_fail(p, unique, 5);
        } else {
            g_hash_table_insert(s->pending, GUINT_TO_POINTER(tag), p);
        }
        g_free(frame);
    }
}

static void wsm_fs_drain_pending_io(VirtIOFsWsm *s)
{
    GHashTableIter it; gpointer k, v;
    g_hash_table_iter_init(&it, s->pending);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        wsm_fs_fail(v, 0, 5);
    }
    g_hash_table_remove_all(s->pending);
}

static int wsm_fs_can_read(void *opaque) { return 64 * 1024; }

static void wsm_fs_read(void *opaque, const uint8_t *buf, int size)
{
    VirtIOFsWsm *s = opaque;
    if (s->rx_len + size > s->rx_cap) {
        s->rx_cap = MAX(s->rx_cap * 2, s->rx_len + size + 4096);
        s->rx = g_realloc(s->rx, s->rx_cap);
    }
    memcpy(s->rx + s->rx_len, buf, size);
    s->rx_len += size;
    while (s->rx_len >= 8) {
        uint32_t len = ldl_le_p(s->rx), tag = ldl_le_p(s->rx + 4);
        if (len < 4 || len > WSM_FS_MAX_FRAME) {
            error_report("virtio-fs-wsm: bad frame length %u from the host daemon", len);
            s->rx_len = 0;
            return;
        }
        if (s->rx_len < 4 + (size_t)len) {
            return;
        }
        PendingReq *p = g_hash_table_lookup(s->pending, GUINT_TO_POINTER(tag));
        if (p) {
            g_hash_table_steal(s->pending, GUINT_TO_POINTER(tag));
            wsm_fs_complete(p, s->rx + 8, len - 4);
        }
        memmove(s->rx, s->rx + 4 + len, s->rx_len - 4 - len);
        s->rx_len -= 4 + len;
    }
}

static void wsm_fs_event(void *opaque, QEMUChrEvent event)
{
    VirtIOFsWsm *s = opaque;
    if (event == CHR_EVENT_CLOSED) {
        s->rx_len = 0;
        wsm_fs_drain_pending_io(s);
    }
}

static void wsm_fs_get_config(VirtIODevice *vdev, uint8_t *config)
{
    VirtIOFsWsm *s = VIRTIO_FS_WSM(vdev);
    WsmFsConfig c = {};
    pstrcpy(c.tag, sizeof(c.tag), s->tag);
    stl_le_p(&c.num_request_queues, s->num_request_queues);
    memcpy(config, &c, sizeof(c));
}

static uint64_t wsm_fs_get_features(VirtIODevice *vdev, uint64_t features, Error **errp)
{
    return features;
}

static void wsm_fs_realize(DeviceState *dev, Error **errp)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFsWsm *s = VIRTIO_FS_WSM(dev);

    if (!s->tag || !s->tag[0] || strlen(s->tag) >= sizeof(((WsmFsConfig *)0)->tag)) {
        error_setg(errp, "virtio-fs-wsm: tag must be 1..35 bytes");
        return;
    }
    if (s->dll && s->root) {
        HMODULE mod = LoadLibraryA(s->dll);
        wchar_t wroot[MAX_PATH];
        if (!mod) {
            error_setg(errp, "virtio-fs-wsm: cannot load %s", s->dll);
            return;
        }
        s->fn_open = (void *)GetProcAddress(mod, "wsmfuse_open");
        s->fn_handle = (void *)GetProcAddress(mod, "wsmfuse_handle");
        s->fn_close = (void *)GetProcAddress(mod, "wsmfuse_close");
        if (!s->fn_open || !s->fn_handle || !s->fn_close ||
            !MultiByteToWideChar(CP_UTF8, 0, s->root, -1, wroot, MAX_PATH) ||
            !(s->srv = s->fn_open(wroot, 0, 1.0))) {
            error_setg(errp, "virtio-fs-wsm: %s did not open %s", s->dll, s->root);
            return;
        }
    } else if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "virtio-fs-wsm: a chardev= or dll=+root= is required");
        return;
    }
    if (!s->num_request_queues) {
        s->num_request_queues = 1;
    }
    virtio_init(vdev, VIRTIO_ID_FS, sizeof(WsmFsConfig));
    s->hiprio = virtio_add_queue(vdev, s->queue_size, wsm_fs_handle_queue);
    s->req = g_new0(VirtQueue *, s->num_request_queues);
    for (int i = 0; i < s->num_request_queues; i++) {
        s->req[i] = virtio_add_queue(vdev, s->queue_size, wsm_fs_handle_queue);
    }
    s->pending = g_hash_table_new(g_direct_hash, g_direct_equal);
    if (!s->srv) {
        qemu_chr_fe_set_handlers(&s->chr, wsm_fs_can_read, wsm_fs_read, wsm_fs_event, NULL, s, NULL, true);
    }
}

static void wsm_fs_unrealize(DeviceState *dev)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);
    VirtIOFsWsm *s = VIRTIO_FS_WSM(dev);

    if (!s->srv) {
        qemu_chr_fe_set_handlers(&s->chr, NULL, NULL, NULL, NULL, NULL, NULL, false);
    } else {
        s->fn_close(s->srv);
        s->srv = NULL;
    }
    wsm_fs_drain_pending_io(s);
    g_hash_table_destroy(s->pending);
    for (int i = 0; i < s->num_request_queues; i++) {
        virtio_delete_queue(s->req[i]);
    }
    virtio_delete_queue(s->hiprio);
    g_free(s->req);
    g_free(s->rx);
    virtio_cleanup(vdev);
}

static const Property wsm_fs_properties[] = {
    DEFINE_PROP_STRING("tag", VirtIOFsWsm, tag),
    DEFINE_PROP_UINT16("num-request-queues", VirtIOFsWsm, num_request_queues, 1),
    DEFINE_PROP_UINT16("queue-size", VirtIOFsWsm, queue_size, 128),
    DEFINE_PROP_CHR("chardev", VirtIOFsWsm, chr),
    DEFINE_PROP_STRING("dll", VirtIOFsWsm, dll),
    DEFINE_PROP_STRING("root", VirtIOFsWsm, root),
};

static const VMStateDescription wsm_fs_vmstate = { .name = "virtio-fs-wsm", .unmigratable = 1 };

static void wsm_fs_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    device_class_set_props(dc, wsm_fs_properties);
    dc->vmsd = &wsm_fs_vmstate;
    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    vdc->realize = wsm_fs_realize;
    vdc->unrealize = wsm_fs_unrealize;
    vdc->get_features = wsm_fs_get_features;
    vdc->get_config = wsm_fs_get_config;
}

/* ---- PCI proxy ---- */
typedef struct VirtIOFsWsmPCI VirtIOFsWsmPCI;
#define TYPE_VIRTIO_FS_WSM_PCI "virtio-fs-wsm-pci-base"
DECLARE_INSTANCE_CHECKER(VirtIOFsWsmPCI, VIRTIO_FS_WSM_PCI, TYPE_VIRTIO_FS_WSM_PCI)

struct VirtIOFsWsmPCI {
    VirtIOPCIProxy parent_obj;
    VirtIOFsWsm vdev;
};

static const Property wsm_fs_pci_properties[] = {
    DEFINE_PROP_UINT32("vectors", VirtIOPCIProxy, nvectors, DEV_NVECTORS_UNSPECIFIED),
};

static void wsm_fs_pci_realize(VirtIOPCIProxy *vpci_dev, Error **errp)
{
    VirtIOFsWsmPCI *dev = VIRTIO_FS_WSM_PCI(vpci_dev);
    DeviceState *vdev = DEVICE(&dev->vdev);

    if (vpci_dev->nvectors == DEV_NVECTORS_UNSPECIFIED) {
        vpci_dev->nvectors = dev->vdev.num_request_queues + 2;
    }
    qdev_realize(vdev, BUS(&vpci_dev->bus), errp);
}

static void wsm_fs_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioPCIClass *k = VIRTIO_PCI_CLASS(klass);
    PCIDeviceClass *pcidev_k = PCI_DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_STORAGE, dc->categories);
    k->realize = wsm_fs_pci_realize;
    device_class_set_props(dc, wsm_fs_pci_properties);
    pcidev_k->vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    pcidev_k->device_id = 0; /* set by virtio-pci from the virtio id (26 -> 0x105a) */
    pcidev_k->revision = 0x00;
    pcidev_k->class_id = PCI_CLASS_STORAGE_OTHER;
}

static void wsm_fs_pci_instance_init(Object *obj)
{
    VirtIOFsWsmPCI *dev = VIRTIO_FS_WSM_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev), TYPE_VIRTIO_FS_WSM);
}

static const VirtioPCIDeviceTypeInfo wsm_fs_pci_info = {
    .base_name = TYPE_VIRTIO_FS_WSM_PCI,
    .non_transitional_name = "virtio-fs-wsm-pci",
    .instance_size = sizeof(VirtIOFsWsmPCI),
    .instance_init = wsm_fs_pci_instance_init,
    .class_init = wsm_fs_pci_class_init,
};

static const TypeInfo wsm_fs_types[] = {
    {
        .name = TYPE_VIRTIO_FS_WSM,
        .parent = TYPE_VIRTIO_DEVICE,
        .instance_size = sizeof(VirtIOFsWsm),
        .class_init = wsm_fs_class_init,
    },
};
DEFINE_TYPES(wsm_fs_types)

static void wsm_fs_pci_register(void)
{
    virtio_pci_types_register(&wsm_fs_pci_info);
}
type_init(wsm_fs_pci_register)
