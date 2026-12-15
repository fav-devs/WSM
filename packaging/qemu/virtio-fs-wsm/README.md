# virtio-fs-wsm: QEMU device for design F (native shared folder)

Status: source written, **not yet compiled**. Needs the reims QEMU build (MSYS2 CLANG64, see
`scripts/build-reims-vgpu.ps1`, `packaging/patches/QEMU-SOURCES.txt`).

Integration into the QEMU tree (vendor/qemu at the baseline commit):

1. Copy `virtio-fs-wsm-pci.c` to `hw/virtio/`.
2. `hw/virtio/meson.build`: add `virtio_pci_ss.add(files('virtio-fs-wsm-pci.c'))` beside the other
   virtio-pci device sources (a Windows build has no vhost-user, so nothing else conflicts).
3. Rebuild. `qemu-system-x86_64 -device help` must list `virtio-fs-wsm-pci`.

VM wiring (vm.toml extra_args; the VM must restart once):

    -chardev socket,id=wsmfs0,host=127.0.0.1,port=17423,nodelay=on
    -device virtio-fs-wsm-pci,chardev=wsmfs0,tag=com.apple.virtio-fs.automount

and on Windows `wsm-virtiofsd.exe <folder> --port 17423` (QEMU is the TCP client; start the daemon first,
or use `server=on` on the chardev and make the daemon connect).

macOS side (verified statically, not yet live): `AppleVirtIOFS` matches virtio device 0x1a / vendor 1af4;
`virtiofs.util -p` probes the tag; the automount tag shows the share as a volume. If the Apple client speaks
FUSE dialect extras that `wsm-virtiofsd` answers with ENOSYS, they show up in the daemon's request log first.
