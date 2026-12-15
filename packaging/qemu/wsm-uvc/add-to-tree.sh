#!/bin/sh
# Copy the wsm-uvc USB camera into a QEMU source tree and register it in hw/usb/meson.build (docs/virtual-devices.md).
# usage: add-to-tree.sh <qemu source dir> <WSM repo dir>        (idempotent; changes nothing else in the tree)
set -eu
Q=${1:?qemu source dir}
R=${2:?WSM repo dir}
D=$Q/hw/usb
[ -f "$D/meson.build" ] && [ -f "$D/desc.h" ] || { echo "not a QEMU tree: $D/meson.build or desc.h missing" >&2; exit 1; }
S=$R/packaging/qemu/wsm-uvc
cp "$S/wsm-uvc.c" "$S/uvc_core.c" "$S/uvc_core.h" "$R/src/wsm-runtime/include/wsm/devices/camera/wsm_uvc_mailbox.h" "$D/"
if ! grep -q "wsm-uvc.c" "$D/meson.build"; then
    printf "\n# WSM camera (WSM repo, packaging/qemu/wsm-uvc)\nsystem_ss.add(when: 'CONFIG_USB', if_true: files('wsm-uvc.c', 'uvc_core.c'))\n" >> "$D/meson.build"
fi
echo "wsm-uvc added to $D"
