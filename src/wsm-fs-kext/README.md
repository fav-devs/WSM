# wsm-fs-kext: WsmFs.kext (experiment 1, compile-only stage)

First de-risking step for the native macOS file-system client described in
`docs/handoff-native-fs-kext.md` (section 6, experiment 1): can a third-party kext still
register and serve a VFS file system on macOS 26?

This directory holds a deliberately tiny, read-only file-system kext. It has been
**compiled and inspected only. It has never been loaded.**

| File | What it is |
|---|---|
| `WsmFs.c` | The kext (C). Registers file-system type `wsmfs` with `vfs_fsadd`; every mount shows `/hello.txt` = `"hello from wsmfs\n"`. |
| `Info.plist` | Bundle `com.wsm.kext.WsmFs`, executable `WsmFs`, libraries `com.apple.kpi.bsd` + `com.apple.kpi.libkern`, `OSBundleRequired = Root`. |
| `mount_wsmfs.c` | User-space mount helper (`mount(2)` with type `"wsmfs"`). |
| `build.sh` | Builds on the guest over ssh, checks imports, copies `WsmFs.kext.tgz` back. |
| `probe/` | Link-only probe of the KPIs the real client will need (`probe.sh`). Never loaded. |

## Build

From Git Bash on the Windows host (guest reachable as `ssh wsm`):

```sh
src/wsm-fs-kext/build.sh                 # default output: $TEMP/wsmfs-kext-out/
src/wsm-fs-kext/build.sh wsm /some/dir   # explicit ssh host and output dir
src/wsm-fs-kext/probe/probe.sh           # optional KPI probe for later milestones
```

On the guest everything lives in `/tmp/wsmfs-build/` (wiped by each run and on reboot).
The scripts never use sudo and never load or install anything.

Toolchain used: Xcode 26.5, Apple clang 21, MacOSX26.5.sdk, `-target x86_64-apple-macos10.15
-mkernel -nostdinc -fno-builtin -fno-common -fno-stack-protector -DKERNEL -DKERNEL_PRIVATE
-DDRIVER_PRIVATE`, headers from `Kernel.framework/Headers`, linked with `-nostdlib -Xlinker -kext
-lkmod libclang_rt.cc_kext.a`. Compiles warning-free with `-Wall -Wextra -Werror`. The only
link warnings say that `libkmod.a` was built for 26.5 while the kext targets 10.15. They are
harmless.

## What was verified (2026-12-09, guest macOS 26.7.3 25G342 x86_64)

* `file`: `Mach-O 64-bit kext bundle x86_64`; `otool -hv`: `KEXTBUNDLE`, `NOUNDEFS DYLDLINK TWOLEVEL`;
  `_kmod_info`, `__realmain` and `__antimain` are present.
* **All 51 imported symbols resolve to public KPIs.** `kmutil libraries -p WsmFs.kext
  --onedef-symbols` (checked against `/System/Library/KernelCollections/BootKernelExtensions.kc`)
  maps every import to `com.apple.kpi.bsd (25.6.0)` or `com.apple.kpi.libkern (25.6.0)`,
  including `vfs_fsadd`, `vfs_fsremove`, `vnode_create`, `vnode_getwithvid`, `vflush`,
  `uiomove`, `uio_*` and all `vnop_*_desc`. Nothing needs `com.apple.kpi.private`, which only
  Apple-signed kexts may link. `kmutil libraries --xml` recommends exactly bsd + libkern, so the
  plist lists only those two.
* The probe's negative control works: `vnode_pagein` and `vnode_pageout` are not exported and
  come back `MISSING`. The check can therefore detect a missing symbol.
* `kmutil print-diagnostics`: `Dependencies: OK`. It also reports `Invalid ownership (501:0)`,
  which is expected because the bundle is in `/tmp` and owned by the user, not root:wheel, and
  `Bad code signature`, because the bundle is only ad-hoc signed. Both errors block
  `kmutil load`. Neither matters for OpenCore `Kernel > Add` injection, which is how this kext
  will be loaded.
* `kextlibs` reports all 51 symbols as "not found". This is a false result: `kextlibs` looks
  for the old symbol-set binaries under `System.kext/PlugIns`, which no longer exist on
  macOS 11+ (only the Info.plists remain). Use `kmutil libraries`.

## KPIs available for the next milestones (`probe/probe.sh`, same guest)

| Need | Headers | Exported to third-party kexts by |
|---|---|---|
| Big cached I/O: `cluster_read/_write(_ext)`, `cluster_pagein/_pageout(_ext)`, `cluster_push`, `cluster_copy_ubc_data`, `cluster_zero` | `sys/ubc.h` | `com.apple.kpi.bsd` |
| UBC: `ubc_setsize/getsize`, `ubc_msync`, `ubc_create_upl`, `ubc_upl_map/unmap/commit_range/abort_range/pageinfo` | `sys/ubc.h` | `com.apple.kpi.bsd` |
| buf / strategy: `buf_alloc/free/setdataptr/map/unmap/setupl/biodone/strategy/...` | `sys/buf.h` | `com.apple.kpi.bsd` |
| Name cache: `cache_enter`, `cache_lookup`, `cache_purge(_negatives)`, `vnode_update_identity` | `sys/vnode.h` | `com.apple.kpi.bsd` |
| Attribute/auth caching: `vfs_setauthcache_ttl`, `vnode_uncache_credentials`; change events: `vnode_notify`, `vnode_ismonitored` | `sys/mount.h`, `sys/vnode.h` | `com.apple.kpi.bsd` |
| PCI device: `IOPCIDevice` (metaClass, `extendedConfigRead32`, `mapDeviceMemoryWithRegister`, `setMemoryEnable`) | `IOKit/pci/IOPCIDevice.h` | `com.apple.iokit.IOPCIFamily (2.9)` |
| DMA / interrupts: `IOBufferMemoryDescriptor::inTaskWithPhysicalMask`, `IOMemoryDescriptor::withAddressRange`, `IO(Filter)InterruptEventSource`, `IOWorkLoop` | `IOKit/*.h` | `com.apple.kpi.iokit` |
| Timers / atomics: `thread_call_*`, `kernel_task`, `OSCompareAndSwap` | `kern/thread_call.h` | `com.apple.kpi.mach`, `com.apple.kpi.libkern` |
| `vnode_pagein`, `vnode_pageout` (kernel-internal pager) | none | **not exported**. Use `vnop_pagein/pageout` with `cluster_pagein/pageout` instead, as HFS and osxfuse do. |

There is no generic attribute-cache KPI. The kext keeps its own attribute cache with
timeouts or leases, the way NFS and osxfuse do. That is expected and fine.

## Design notes for review (WsmFs.c)

* **Vnode cache.** Each mount holds two slots (root, hello.txt), each with a cached
  `vnode_t` and its `vid`. A cached vnode is re-validated with `vnode_getwithvid`, which is the
  documented pattern and relies on vnodes being type-stable. While one thread creates a vnode,
  the slot is marked busy and other threads `msleep` on it. `vnop_reclaim` clears the slot and
  calls `wakeup`. The per-mount mutex is never held across a VFS call.
* **Unmount.** It calls `vflush`, adding `FORCECLOSE` for `MNT_FORCE`. If any slot still holds
  a vnode afterwards, it refuses with `EBUSY` and does not free memory a live vnode points to.
  Stop calls `vfs_fsremove`, which returns `EBUSY` while anything is mounted, so the kext
  refuses to unload.
* **readdir.** It returns the legacy 32-bit-ino `struct dirent`. A `_Static_assert` breaks the
  build if the kernel headers ever change that layout. Offsets are entry indices.
  `VNODE_READDIR_EXTENDED` is not advertised.
* **Registration flags.** `VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM |
  VFS_TBL64BITREADY`. The volume is not `VFS_TBLLOCALVOL` and has no generic mount args. The
  mount sets `MNT_RDONLY | MNT_NOSUID | MNT_NODEV` and fills in `f_mntfromname` itself.

## Open questions / next steps

1. **Load test (not done; needs the dev VM from handoff section 7).** Inject through OpenCore
   `Kernel > Add` into a copy of `opencore.qcow2`, boot the overlay VM, then run
   `sudo ./mount_wsmfs none /tmp/m && ls -la /tmp/m && cat /tmp/m/hello.txt && umount /tmp/m`
   and read `log show --last 5m --predicate 'eventMessage CONTAINS "WsmFs"'`.
2. `mount -t wsmfs` needs `mount_wsmfs` installed in `/sbin`, `/usr/sbin` or
   `/System/Library/Filesystems/wsmfs.fs/Contents/Resources/`. Those locations are on the
   sealed system volume or are SIP-protected, so expect to run the helper directly or ship a
   `wsmfs.fs` bundle in `/Library/Filesystems` (to be checked).
3. Do OpenCore `Kernel > Add` kexts whose `OSBundleRequired` is `Root` get linked into the
   boot KC on macOS 26 x86_64 the same way `Graft.kext` and the other project kexts do? Copy
   whatever plist keys those kexts use.
4. TCC: does a kext-backed volume count as a network or removable volume for the privacy
   prompts (handoff section 4)? Only a load test can tell.
5. `msleep` with `PINOD` and no `PCATCH` is uninterruptible. That is fine for the toy. The real
   client should use `PCATCH` plus timeouts on anything that waits for the host.
