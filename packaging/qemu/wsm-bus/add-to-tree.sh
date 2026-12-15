#!/bin/sh
# Copy the wsm-bus-pci device into a QEMU source tree and register it in hw/virtio/meson.build, next to wsm-fs-pci.c.
# usage: add-to-tree.sh <qemu source dir> <WSM repo dir>        (idempotent; changes nothing else in the tree)
set -eu
Q=${1:?qemu source dir}
R=${2:?WSM repo dir}
D=$Q/hw/virtio
[ -f "$D/meson.build" ] || { echo "not a QEMU tree: $D/meson.build missing" >&2; exit 1; }
cp "$R/packaging/qemu/wsm-bus/wsm-bus-pci.c" "$R/src/wsm-runtime/include/wsm/bus/wsm_bus_proto.h" "$D/"
if ! grep -q "wsm-bus-pci.c" "$D/meson.build"; then
    sed -i "5a system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-bus-pci.c'))" "$D/meson.build"
fi
echo "wsm-bus-pci added to $D"
