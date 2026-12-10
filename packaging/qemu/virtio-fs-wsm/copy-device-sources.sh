#!/bin/bash
# Copies the wsm-fs-pci device sources from a WSM worktree into the QEMU tree of C:\wsmq (made by 0-rebuild-all.sh).
# Then run rebuild-qemu-incremental.sh. Run from Git Bash: copy-device-sources.sh <path to the WSM worktree>
set -e
REPO="${1:?usage: copy-device-sources.sh <WSM worktree>}"; T=/c/wsmq/reims-vgpu/vendor/qemu/hw/virtio
[ -d "$T" ] || { echo "no QEMU tree at $T: run 0-rebuild-all.sh once"; exit 1; }
cp "$REPO/packaging/qemu/virtio-fs-wsm/wsm-fs-pci.c" "$REPO/src/wsm-fs-kext/wsm_fs_proto.h" "$REPO/src/wsm-macfs/include/wsm_rev_ring.h" "$T/"
echo "copied wsm-fs-pci.c, wsm_fs_proto.h, wsm_rev_ring.h to $T"
