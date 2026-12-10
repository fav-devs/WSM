# Real-Mac deployment: newer reims-vgpu stack on the AMD RX 5700

`deploy.ps1 -DryRun` first (read-only: checks files, the fixed WsmFsClient build, free space, wsmd). `deploy.ps1` does it; `rollback.ps1` undoes it.
Backups are `*.pre-gpuswap` next to the originals (qemu\current, vm.toml, opencore.qcow2, OVMF_VARS.fd, reims-ctl.exe, reims-util.exe, config\reims-ctl).
Inputs (defaults in the script): the QEMU build in C:\wsmq\data\reims-ctl\qemu\20261209-211602-e32ef4a27, reims-ctl/util e32ef4a (the nightly's bin\),
WsmFsClient.kext.tgz + inject-kext.sh in C:\wsmq\xfer (the deploy refuses a WsmFsClient without the VFS wait: cold-boot panic).
Order: stop Mac -> backups -> install QEMU + reims-ctl -> opencore rebuilt on a copy (update-opencore) -> vm.toml MESA_VK_DEVICE_SELECT=1002:731f
-> start -> inject kext from inside the Mac -> reboot -> verify.
NOT done by it: adaptive memory. wsm-bus-pci balloon=discard hung the guest ~90 s after the first shrink on this stack (clone tests, both GPUs);
decommit gave nothing back (Windows freed 0.0 GB). Details in docs/amd-gpu.md. Run `wsmg memory disable` on the Mac if it was enabled.
Not tested on the real Mac: everything above was run on a flattened clone (`wsm-clone-amdtest`) only; the registry migration the newer reims-ctl runs on the real
config (config\reims-ctl\migrations.*) is the part the clone could not show (that is why config\reims-ctl is backed up).
