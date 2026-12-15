# WSM's QEMU patches rebased onto qemu-reims-vgpu e887a6a (reims-vgpu e32ef4a, metal2vulkan ff9c913fa)

`wsm-qemu-all-on-e887a6a.patch` = the 7 WSM patches (QEMU-SOURCES.txt) + the wsm-fs-pci / virtio-fs-wsm / wsm-probe devices
(feature/native-storage), as one `git diff e887a6a`; apply with `git apply --index` in vendor/qemu.
Rebase result: everything applied clean except target/i386/whpx/whpx-all.c, where upstream now has its own throwaway-partition
probe (the Windows 10 compat patch's purpose): upstream's version was kept in those 7 hunks; keep-vcpu0, nested-virt and startup-IPI hunks apply.
metal2vulkan: `packaging/patches/metal2vulkan-vk-incomplete.patch` still applies to ff9c913fa unchanged (git apply --check ok).
reims-vgpu Cargo.toml: the same [patch."https://github.com/steelbrain/metal2vulkan"] block as before.
Build NOT finished: C: ran out of room (needs ~12 GB free for the cargo + QEMU build; 4.4 GB left).
Why: the old AMD device-lost fault (metal2vulkan 7a066a4b8) is fixed in ff9c913fa. See docs/amd-gpu.md.
