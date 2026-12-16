#!/bin/sh
# Copy the wsm-bt USB Bluetooth dongle into a QEMU source tree and register it in hw/usb/meson.build
# (docs/virtual-devices.md, "Bluetooth").
# usage: add-to-tree.sh <qemu source dir> <WSM repo dir>        (idempotent; changes nothing else in the tree)
set -eu
Q=${1:?qemu source dir}
R=${2:?WSM repo dir}
D=$Q/hw/usb
[ -f "$D/meson.build" ] && [ -f "$D/desc.h" ] || { echo "not a QEMU tree: $D/meson.build or desc.h missing" >&2; exit 1; }
S=$R/packaging/qemu/wsm-bt
cp "$S/wsm-bt.c" "$S/btusb_core.c" "$S/btusb_core.h" "$R/src/wsm-runtime/include/wsm/devices/bluetooth/wsm_bt_link.h" "$D/"
if ! grep -q "wsm-bt.c" "$D/meson.build"; then
    printf "\n# WSM Bluetooth (WSM repo, packaging/qemu/wsm-bt)\nsystem_ss.add(when: 'CONFIG_USB', if_true: files('wsm-bt.c', 'btusb_core.c'))\n" >> "$D/meson.build"
fi
echo "wsm-bt added to $D"
