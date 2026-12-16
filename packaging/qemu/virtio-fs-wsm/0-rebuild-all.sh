#!/bin/bash
# Unattended rebuild of the reims QEMU + virtio-fs-wsm device in C:\wsmq (docs/native-storage.md). Run from Git Bash.
# usage: 0-rebuild-all.sh <path to the WSM worktree>   (about 35-40 minutes, ~7.5 GB)
set -e
REPO="$1"; W=/c/wsmq; P="$REPO/packaging/patches"; D="$REPO/packaging/qemu/virtio-fs-wsm"
mkdir -p $W; cd $W
if [ ! -x msys64/usr/bin/bash.exe ]; then
  curl -sL -o msys2.sfx.exe https://github.com/msys2/msys2-installer/releases/download/nightly-x86_64/msys2-base-x86_64-latest.sfx.exe
  ./msys2.sfx.exe -y -o'C:\wsmq' >/dev/null
  [ -x msys64/usr/bin/bash.exe ] || { mv wsmq/msys64 . 2>/dev/null || true; }
  MSYSTEM=CLANG64 msys64/usr/bin/bash.exe -lc 'true'
fi
cp "$D/1-install-msys2-packages.sh" "$D/2-build-qemu.sh" "$D/rebuild-qemu-incremental.sh" $W/
[ -f $W/.pkgs-done ] || { MSYSTEM=CLANG64 msys64/usr/bin/bash.exe -lc 'bash /c/wsmq/1-install-msys2-packages.sh' && touch $W/.pkgs-done; }
if [ ! -d reims-vgpu/.git ]; then
  git clone -q --no-checkout https://github.com/steelbrain/reims-vgpu.git reims-vgpu
  git -C reims-vgpu checkout -q 3731afd9b13416a24f74ec27a90b3913aef2dcc0
  git -C reims-vgpu submodule update --init --depth 1 vendor/qemu
  for f in qemu-whpx-win10-compat qemu-whpx-win10-startup-ipis qemu-whpx-nested-virt-nonfatal qemu-whpx-keep-vcpu0 qemu-vnc-60hz-refresh qemu-display-latency qemu-usb-kbd-1ms; do
    git -C reims-vgpu/vendor/qemu apply "$P/$f.patch"; done
  git clone -q https://github.com/steelbrain/metal2vulkan.git metal2vulkan-wsm
  git -C metal2vulkan-wsm checkout -q 0b0ac58eb0f69ed3b37007fbdf3b135a46f90699
  git -C metal2vulkan-wsm apply "$P/metal2vulkan-vk-incomplete.patch"
  git -C reims-vgpu apply "$P/reims-vgpu-use-patched-metal2vulkan.patch"
  python - <<PY
p="$(cygpath -m "$W")/reims-vgpu/vendor/qemu/scripts/symlink-install-tree.py"  # Windows python cannot open /c/... paths
s=open(p).read()
s=s.replace("    try:\n        os.symlink(source, bundle_dest)","    if os.name == 'nt':\n        continue\n    try:\n        os.symlink(source, bundle_dest)")
open(p,"w").write(s)
PY
fi
cp "$D"/*.c "$REPO/src/wsm-fs-kext/wsm_fs_proto.h" $W/reims-vgpu/vendor/qemu/hw/virtio/
grep -q virtio-fs-wsm-pci $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build || sed -i "5a system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('virtio-fs-wsm-pci.c'))" $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build
grep -q wsm-fs-pci $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build || sed -i "5a system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-fs-pci.c'))" $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build
grep -q wsm-probe-pci $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build || sed -i "5a system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-probe-pci.c'))" $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build
grep -q wsm-probe-pci $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build || sed -i "5a system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('wsm-probe-pci.c'))" $W/reims-vgpu/vendor/qemu/hw/virtio/meson.build
# WSM bus (docs/wsm-bus.md): a separate device; wsm-fs-pci above is untouched by it.
[ -x "$REPO/packaging/qemu/wsm-bus/add-to-tree.sh" ] && sh "$REPO/packaging/qemu/wsm-bus/add-to-tree.sh" $W/reims-vgpu/vendor/qemu "$REPO"
[ -x "$REPO/packaging/qemu/wsm-uvc/add-to-tree.sh" ] && sh "$REPO/packaging/qemu/wsm-uvc/add-to-tree.sh" $W/reims-vgpu/vendor/qemu "$REPO"
[ -x "$REPO/packaging/qemu/wsm-bt/add-to-tree.sh" ] && sh "$REPO/packaging/qemu/wsm-bt/add-to-tree.sh" $W/reims-vgpu/vendor/qemu "$REPO"
MSYSTEM=CLANG64 msys64/usr/bin/bash.exe -lc 'bash /c/wsmq/2-build-qemu.sh'
echo REBUILD-ALL-DONE
