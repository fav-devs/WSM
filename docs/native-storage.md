# Native storage study: one code folder for Windows and the Mac

Requirement: the Mac sees the code folder as a real local drive, Windows keeps working on the same files, no
"shared folder over the network". Dev servers on both sides, Xcode / git / node must be fast, Windows is the
source of truth but writes may go both ways.

Measured on the live setup on 2026-12-09 (QEMU 11.1.90 + WHPX, macOS 26.7.3 guest, 5 vCPU, 10 GiB, SIP on).
Another agent was running GPU tests on the same host, so all numbers are +/- 30 %. Scripts: `tools/storage-bench/`.

## Physics (what cannot be done)

* Two OSes cannot mount one block device read-write at the same time without a cluster file system. Any "same disk,
  both sides" design is *exclusive ownership with handoff*, or a *sync*.
* macOS 26 reads NTFS but does not write it; Windows cannot read APFS or HFS+ at all (exFAT and FAT: both).
  exFAT has no symlinks, no xattrs, no hard links, so it cannot hold `node_modules/.bin`, frameworks or DerivedData.
* The Mac kernel *does* ship `AppleVirtIOFS`, `AppleVirtIO9P`, `AppleVirtIOConsole`, `AppleVirtIOSocket` and
  `/sbin/mount_virtiofs` (found in `BootKernelExtensions.kc`). But our Windows QEMU build has none of the host halves:
  `-device help` lists virtio-serial, virtio-blk, nvme, usb-storage and no virtio-9p, vhost-user-fs, vhost-vsock or
  ivshmem (vhost-* need Linux fd passing). A virtio-fs/9p device written into our QEMU fork is the only route to a
  truly native shared file system; it is a QEMU rebuild project, not a prototype. (Design F below.)

## Live-VM facts that decide the designs

| Fact | Evidence | Consequence |
|---|---|---|
| PCI hot-add is impossible on the running VM | `device_add virtio-serial-pci,bus=pcie.0` -> "Bus 'pcie.0' does not support hotplugging"; the only `pcie-root-port` has no `id`, so it cannot be addressed | virtio-blk / virtio-serial / a second NIC need a vm.toml change and a restart |
| USB hot-add works | `blockdev-add` + `device_add usb-storage,bus=xhci.0` -> macOS shows a new external disk in ~3 s; `diskutil eraseDisk APFS` works; detach with `device_del` + `blockdev-del` | the only no-restart attach |
| **TCC blocks external disks from ssh/root** | after mounting the USB APFS volume, `ls`/`mkdir`/`touch`/`dd /dev/rdisk3` all give "Operation not permitted", even with sudo; boot-disk raw access is blocked the same way | each Mac app (Terminal, Xcode, sshd for remote logins) needs the "Removable Volumes" / Full Disk Access approval once. An *internal* disk (virtio-blk cold-plug) has no such prompt. I could not run file benchmarks on the USB volume for this reason and did not touch Privacy settings on the owner's Mac |
| Windows can only mount a VHDX with admin | `Mount-DiskImage` non-admin: first fails with "must not be sparse" (qemu-img creates NTFS-sparse files; `fsutil sparse setflag 0` fixes that), then "A required privilege is not held" | Windows-side mounting is an admin step; a read-only user-space APFS/exFAT reader (e.g. libfsapfs) is the no-admin alternative, not built |
| `no-autopause` existed at start, then the VM was restarted by another agent (the GPU test) | `qemu.1.log` rotated 00:11; my ssh dropped | I did not restart anything |

## Measured numbers

Guest local disk (APFS on virtio-blk, qcow2 on the host NVMe) is what a *cold-plugged native dev disk* would deliver, since it
is the same stack (`tools/storage-bench/gbench.py`, 256 MiB sequential with F_NOCACHE, 2000 x 4 KiB files):

| | seq write | seq read | create files/s | stat/s | read 4 KiB files/s | delete/s |
|---|---|---|---|---|---|---|
| Guest local APFS (native) | 180-300 MB/s | 410-425 MB/s | 2.1-2.3k | 83-108k | 15-16k | 6-9k |

Network paths (guest <-> host through QEMU user-mode NAT, 10.0.2.2):

| Path | Throughput | Latency / small files |
|---|---|---|
| Raw TCP, no crypto (`gnet.py`) | guest->host 45-72 MB/s, host->guest 125-172 MB/s (a 256 MB run killed the ssh session twice) | RTT 1 byte: 270-330 us median |
| ssh stream, aes128-gcm | 40-63 MB/s either way | new `ssh host true`: 228 ms (Windows OpenSSH has no ControlMaster) |
| ssh stream, chacha20-poly1305 | 28-65 MB/s | |
| ssh stream, aes256-ctr | 48-63 MB/s | |
| SFTP via wsmfs (owner's earlier numbers) | 10-14 MB/s | ~13 ms per small file |
| Direct TCP file protocol, no crypto (`fsrv.py`/`gfs.py`, 4 KiB files) | 1 conn 78 MB/s, **4 conn 213 MB/s** | sequential GET 1.3-1.4 ms (first read of a fresh file 10 ms: Windows first-touch/Defender), **pipelined 3,100 files/s**, STAT 1,800/s sequential |

Takeaways: the 13 ms/file and 10-14 MB/s of wsmfs are not the NAT's limit. Slirp does 125+ MB/s and 0.3 ms RTT; the gap is
one-request-at-a-time SFTP, crypto, and first-touch scanning. A pipelined, multi-connection protocol gets 3k files/s and
200 MB/s. That is still 5x slower than native for small files and cannot give a macOS-native feeling for `git status`
(100k stats/s native vs 1.8k/s remote), but it is fine for browsing and editing source.

## Ranked designs

| # | Design | Mac speed | Windows access | Admin | Restart | Verdict |
|---|---|---|---|---|---|---|
| 1 | **E: native APFS disk for artefacts and deps + two-way sync of source** | native (table above) for build, git objects, node_modules; source is a local copy | source files live in the Windows folder, always accessible; the artefact disk is invisible to Windows (that is the point) | none (USB hot-add) | none for USB; virtio-blk needs one | **Recommended.** Prototype built |
| 2 | A: native APFS dev disk alone | native | only when the VM is stopped (handoff), via admin Mount-VHD or a user-space reader | admin for Windows side | none (USB) | good for the Mac-only artefact store; not a shared folder |
| 3 | D: tuned networked folder (pipelined TCP, no crypto on loopback, metadata cache + change notifications) | 3k small files/s, 200 MB/s | live | none | none | best live two-sided view; not native; keep wsmfs for browsing |
| 4 | C: non-IP channel (virtio-serial) + user-space FS (macFUSE 5/FSKit, FUSE-T) | unknown, likely 100s of MB/s, still a remote FS | live | none | yes | unproven: needs restart, whether `AppleVirtIOConsole` exposes a `/dev/cu.*` is unverified, FSKit/macFUSE need a system-extension approval (SIP is on; an unsigned FSKit module cannot be enabled), FUSE-T is an NFS loopback inside the guest |
| 5 | B: physical partition passthrough | native-ish | exclusive: Windows must take it offline | admin | maybe | no: needs admin, destructive risk to real disks, no advantage over a VHDX |
| F | Add virtio-fs/9p to the QEMU fork (macOS driver already present) | near native | live | none | yes | the real "native shared folder"; a QEMU device project, out of scope here |

### Why E wins

The slow things on a networked folder are exactly the things a dev disk is good at: millions of tiny metadata operations
(git, node_modules, DerivedData, Spotlight, Xcode indexing). Keep those on the Mac's own APFS volume. Source files are small
and change by human edits, which a sync handles with sub-second latency and without any per-file round trip at build time.
Windows stays the source of truth: on a conflict the Windows copy wins and the Mac copy is saved as `name.mac-conflict`.

Per-project `.wsmignore` (plus defaults: `node_modules`, `.build`, `DerivedData`, `build`, `dist`, `target`, `Pods`) decides what
stays Mac-only. Dev servers on both sides work because each side has its own full tree.

## What exists in this branch (all off by default)

* `src/wsm-runtime/include/wsm/storage_disk.hpp`: pure builders for the dev disk (qemu-img args, QMP attach/detach, vm.toml
  cold-plug args, handoff owner rule, guest format/eject commands). Test: `tests/wsm_storage_disk_tests.cpp` (passes).
* `wsm storage create|attach|detach|format|status|cold-args`: verified end to end on the live VM with a 2 GiB scratch image:
  create, USB hot-add, `diskutil eraseDisk APFS`, detach, all reversible; nothing touched `disk.qcow2` or any existing volume.
* `src/wsm-storage/wsm_sync.py` (+ `test_wsm_sync.py`, 5 tests pass): the two-way, Windows-wins, ignore-list sync core
  (digest-based three-way state). It runs on two directory trees; the real deployment runs it against the Mac copy
  (over ssh, or inside the guest) and a watcher (ReadDirectoryChangesW on Windows, FSEvents on the Mac) to trigger it.

## Steps for the owner

1. No admin: `wsm storage create D:\wsm\dev.raw --size 64`, `wsm storage attach`, `wsm storage format DEV`, then in the Mac
   approve "Removable Volumes" access for Terminal/Xcode the first time they open `/Volumes/DEV`. `wsm storage detach` ejects first.
2. Better, one restart (do it when no other test is using the Mac): `wsm storage cold-args` prints the `extra_args` to paste into
   vm.toml; the disk then appears as an *internal* virtio-blk disk (no TCC prompt, no USB overhead). Also add `id=wsmrp0` to the
   existing `pcie-root-port` so later devices can be hot-added.
3. Run `wsm_sync.py <windows folder> /Volumes/DEV/<project>` (or schedule it) for source files only.

## Risks

* TCC "Removable Volumes" prompts for every new Mac app on a USB disk (internal virtio-blk avoids it).
* The image is open by QEMU while attached: Windows must not mount/copy it then (`wsm storage status` shows the owner).
* NTFS-sparse images cannot be mounted by Windows; clear the flag with `fsutil sparse setflag <file> 0`.
* Sync cannot merge text; conflicts keep both copies. Do not sync `.git` between sides; keep one repository per side
  (or the repo on one side only) to avoid index corruption.
* Everything measured while a GPU test was running on the same host.

## Not done / unverified

* virtio-serial throughput and macOS binding (needs a restart and a vm.toml change: `-device virtio-serial-pci,id=wsmvs
  -chardev socket,id=wsmch,path=...,server=on,wait=off -device virtserialport,chardev=wsmch,name=com.wsm.fs`).
* File-level benchmarks on the USB volume (blocked by TCC), FSKit/macFUSE/FUSE-T installation (would modify the owner's Mac).
* A user-space APFS/exFAT reader on Windows for no-admin offline access.

## Design F: it works (live test 2026-12-09)

I rebuilt the reims QEMU (same baseline `4571bc5` + the 7 WSM patches, MSYS2 CLANG64, build in `C:\wsmq`, installed WSM untouched) with a
new `virtio-fs-wsm-pci` device (`packaging/qemu/virtio-fs-wsm/`) and booted the owner's Mac once with it, serving a scratch folder
through `wsm-virtiofsd` (`src/wsm-virtiofs/`). Result:

* macOS bound `AppleVirtIOFS` to the device on its own and **auto-mounted it as the volume "My Shared Files"** (tag
  `com.apple.virtio-fs.automount`). No guest software, no ssh, no SFTP, no network stack: virtqueue to a Windows folder.
* The Mac reads Windows files, creates files and folders that show up on Windows, truncates, renames and deletes; Windows-side
  files are found by name immediately.
* Measured through the Mac's own file APIs (`tools/storage-bench/gbench.py`, scratch share, 1000 files):

| | seq write | seq read (cold) | create/s | stat/s | read small/s | delete/s |
|---|---|---|---|---|---|---|
| virtio-fs share (first version) | 8-16 MB/s | 9-15 MB/s | 175-230 | 2,500 | 600-650 | 770-840 |
| Mac local APFS (reference) | 300 MB/s | 470 MB/s | 3,600 | 120,000 | 20,000 | 8,500 |
| wsmfs SFTP (owner's earlier numbers) | | 10-14 MB/s | | | | ~13 ms per file |

* Why it is slow: the Apple client sends **only 4 KiB reads and writes**, one at a time (`INIT`: minor 36, max_readahead 16384, no async
  flag); the daemon's own time per request is 0.04 ms and its socket backlog is ~0. The ceiling is the round trip per request
  (~0.33 ms: guest interrupt, QEMU main loop, loopback TCP, back), so ~3,000 requests/s x 4 KiB = 12 MB/s. Repeat reads are served
  from macOS's page cache (instant).
* Known issues: a directory listing on the Mac can lag behind Windows-side changes (lookup by name is fine); no symlinks, hard links
  or xattrs yet (ENOSYS); one connection, requests served in order; Linux errno values on the wire.

What would make it fast (not done): cut the per-request latency (move the FUSE server into QEMU, or a shared-memory ring instead of loopback
TCP and the QEMU main loop), find whether the Apple client uses bigger requests when the device offers other flags (`max_pages`, writeback cache),
and add `FUSE_NOTIFY_INVAL_*`-style invalidation for coherence. Until then the share is suited to browsing and editing, and design E stays the
answer for builds.

### Latency work (second live test, same day)

Hypothesis: the ~0.33 ms per request was the loopback TCP hop plus QEMU's main loop. I moved the FUSE server into QEMU
(`wsmfuse.dll`, loaded by `virtio-fs-wsm-pci,dll=...,root=...`: a request is one function call on the vCPU thread, no socket, no
thread hop) and re-ran the same benchmark on the live Mac:

| | seq read | seq write | stat/s | creates/s |
|---|---|---|---|---|
| daemon over loopback TCP | 9-15 MB/s | 8-16 MB/s | 2,500 | 175-230 |
| in-process DLL | 9-18 MB/s | 8-15 MB/s | 3,000-3,600 | 95-130 |

No real change, so the host was never the bottleneck: its time per request is ~0.04 ms. The floor, ~0.25-0.3 ms per request, is on the
Mac side (AppleVirtIOFS and the VFS path in a WHPX guest), and the Apple client sends one 4 KiB request at a time and offers no
async-read or large-I/O flags (`INIT` flags 0x60000000, max_readahead 16 KiB). Keeping five vCPUs busy did not help (it hurt).
Conclusion: **a virtio-fs share on this stack tops out near 15 MB/s cold and ~3,000 metadata operations/s**, whatever the host does.
Warm data comes from macOS's page cache. The only ways to do better are fewer requests (longer attribute/entry timeouts, at the cost of
slower visibility of Windows-side edits; change notifications if the Apple client honours virtio-fs notifications, untested) or not
using the share for the hot path, which is design E.

So the ranking stands, with F now proven rather than theoretical: **E for building, F as the single-copy folder for browsing and editing.**
The in-process mode is optional and not faster; it also runs file I/O on the vCPU thread, so the daemon mode is the safer default.

### How to rebuild the test QEMU (C:\wsmq was deleted to free ~7.5 GB)

All scripts are in `packaging/qemu/virtio-fs-wsm/`. About 7.5 GB and 30-40 minutes. Use a path without spaces.

1. Make `C:\wsmq`; download `https://github.com/msys2/msys2-installer/releases/download/nightly-x86_64/msys2-base-x86_64-latest.sfx.exe`
   and run it with `-yo"C:\wsmq"` (creates `C:\wsmq\msys64`). Do not extract into another tool's folder.
2. `MSYSTEM=CLANG64 C:\wsmq\msys64\usr\bin\bash.exe -lc 'bash 1-install-msys2-packages.sh'` (pacman: clang, lld, meson, ninja, glib2, pixman,
   libslirp, gtk3, libusb, usbredir, gnutls, dtc, spice-protocol, zstd, libva, mesa).
3. `git clone https://github.com/steelbrain/reims-vgpu C:\wsmq\reims-vgpu`, `git checkout 3731afd9b13416a24f74ec27a90b3913aef2dcc0`,
   `git submodule update --init --depth 1 vendor/qemu` (gives QEMU `4571bc5`).
4. In `vendor/qemu` apply, in order, from `packaging/patches/` (`git apply`): `qemu-whpx-win10-compat`, `qemu-whpx-win10-startup-ipis`,
   `qemu-whpx-nested-virt-nonfatal`, `qemu-whpx-keep-vcpu0`, `qemu-vnc-60hz-refresh`, `qemu-display-latency`, `qemu-usb-kbd-1ms`.
   Clone `steelbrain/metal2vulkan` at `0b0ac58e` to `C:\wsmq\metal2vulkan-wsm`, apply `metal2vulkan-vk-incomplete.patch` there, and apply
   `reims-vgpu-use-patched-metal2vulkan.patch` in the reims-vgpu checkout.
5. Copy `virtio-fs-wsm-pci.c` to `vendor/qemu/hw/virtio/` and add after the `virtio-pci.c` line of `hw/virtio/meson.build`:
   `system_virtio_ss.add(when: 'CONFIG_VIRTIO_PCI', if_true: files('virtio-fs-wsm-pci.c'))`.
6. Without Developer Mode or admin, QEMU's `scripts/symlink-install-tree.py` fails (WinError 1314): make it `continue` before `os.symlink` when `os.name == 'nt'`.
7. `MSYSTEM=CLANG64 ... bash 2-build-qemu.sh` (runs reims' `install-ctl.sh --yes` with Cargo/Rustup/data dirs under `C:\wsmq`). The QEMU exe is
   `C:\wsmq\cache\reims-ctl\qemu-build-windows-x86_64\qemu-system-x86_64.exe` (put `C:\wsmq\msys64\clang64\bin` on PATH). Later device edits:
   `bash rebuild-qemu-incremental.sh` (about 1 minute).
8. Build the host side with CMake (`wsm-virtiofsd`, `wsmfuse` targets). Test VM: stop the Mac with `POST http://127.0.0.1:17421/api/vm/stop`, start
   `wsm-virtiofsd.exe <folder> --port 17423`, run `launch-test-vm.ps1` (the installed VM's command line plus the virtio-fs device; the in-process variant
   uses `dll=`/`root=`). When done: `ssh wsm 'sudo shutdown -h now'`, then `POST /api/vm/start` so the normal daemon and installed QEMU run the Mac again.

### Note: the AppleVirtIOFS client limit

macOS's virtio-fs client sends reads and writes of exactly 4 KiB, one request at a time, and offers no async-read or large-I/O flags (FUSE `INIT` minor 36,
max_readahead 16 KiB, flags 0x60000000). With about 0.25-0.3 ms per request on this stack that is a ceiling of ~12-18 MB/s and ~3,000 metadata operations/s,
independent of how fast the host side is (measured with a loopback daemon and with an in-process DLL: same result). Native speed therefore needs a local copy
(design E), not a shared mount.

## Design H: the macOS kernel NFS client (live test 2026-12-09)

Suggested by an independent design review (Opus): the Apple virtio-fs client is the bottleneck, but macOS's in-kernel NFS client batches, reads ahead
and caches. Test: WinNFSd 2.4 (an old single-threaded NFSv3 server) on 127.0.0.1, reached from the Mac at 10.0.2.2 through QEMU's NAT, mounted with
`mount -t nfs -o vers=3,tcp,rsize=1048576,wsize=1048576,readahead=128,rdirplus,actimeo=60,port=2049,mountport=1058,locallocks,nolockd`.
Run from Terminal after allowing its "access files on a network volume" prompt (ssh and root are blocked by that privacy control; a real Mac app gets the
same one-time prompt).

| | NFS (WinNFSd, old server) | virtio-fs (Apple client) | local APFS |
|---|---|---|---|
| seq read, cold | 80 MB/s | 9-18 MB/s | 410-470 MB/s |
| seq read, warm (page cache) | 7.9 GB/s | same | |
| seq write | 63 MB/s | 8-16 MB/s | 180-300 MB/s |
| stat, warm | 152,000/s | (1 s attr timeout) 3,000/s | 83-120k/s |
| stat, cold | 892/s | 2,500/s | |
| read small files, warm | 12,400/s | 600/s | 15-20k/s |
| create / delete | 173 / 148 per s | 175-230 / ~800 | 2.1-3.6k / 6-8k |
| `ls -l` of a 3,000-file directory, cold | 6.3 s (2 ms/file: this server has no useful readdirplus) | | |
| Windows edit visible on the Mac | after the attribute cache expires (87 s with actimeo=60) | ~1 s | |

Reading: with the client's caching, warm metadata reaches native class and bulk is 5-6x better than virtio-fs even through an old server and QEMU's NAT.
Cold per-file operations are limited by the server (WinNFSd answers ~1 ms per call and does not batch), and coherence is bounded by `actimeo`.
A purpose-built server (async, READDIRPLUS with attributes, NTFS-aware, with a change journal feeding short cache invalidation) is what the design needs;
none of that was built yet. Cleanup after the test: the share was unmounted by restarting the Mac, the server and test data were removed.

## Design A (own macOS file-system kext): experiment 1 result (2026-12-09)

Question: can a custom VFS kext load and mount on this Mac (macOS 26.7.3, SIP on)? **Yes.**

* `src/wsm-fs-kext/` (`WsmFs.c`): a read-only in-memory file system "wsmfs" built on the Kernel.framework KPIs. It compiles and links as an x86_64 kext
  with Xcode 26.5; `kmutil libraries` shows all 51 imports resolve to `com.apple.kpi.bsd` / `com.apple.kpi.libkern` (so `vfs_fsadd`, `vnode_create`, `uio_*`,
  `cache_enter/lookup`, `cluster_read/write`, `cluster_pagein/pageout`, `ubc_*`, `buf_*`, `vnode_notify` are all available to third-party kexts).
  Not exported: `vnode_pagein`/`vnode_pageout` (use `cluster_pagein`/`cluster_pageout`, as HFS/osxfuse do). `kextlibs` is useless on macOS 11+; use `kmutil libraries`.
* Loading: injected through OpenCore (Kernel > Add) into a **disposable dev VM** (overlay on the real disk, copy of the OpenCore image). A kext with no IOKit personality
  is in the boot collection but not started automatically: `sudo kmutil load -b com.wsm.kext.WsmFs` starts it (works with SIP enabled) and the kernel log shows
  `WsmFs: registered file system "wsmfs"`.
* Mounting: `mount("wsmfs", dir, MNT_RDONLY, NULL)` from a small C program works; `stat` of `hello.txt` returns 17 bytes, mode r--r--r--.
* Found: `ls`/`cat` on that mount from an ssh session failed with "Operation not permitted" because the volume was not marked local (the privacy control treats it as a
  network volume). The fix, adding `VFS_TBLLOCALVOL` and `MNT_LOCAL`, is in the source but was not yet verified on a running dev VM.
* Dev workflow (scripts in `packaging/qemu/virtio-fs-wsm/`): `devvm.ps1 -Setup` (real VM must be stopped; overlay + copies under `C:\wsmq\dev`, ~2.4 GB after a boot), `devvm.ps1`
  (ssh 127.0.0.1:2223, needs a `wsmdev` ssh alias), `inject-kext.sh` (run in the dev VM), `devcycle.sh`. Verified that the real `disk.qcow2` is unchanged afterwards
  (same size and timestamp). Never run the dev VM and the real VM together; discard the overlay after the real VM has run.
* Still open: the round-trip floor and shared-memory bulk path (`src/wsm-probe-kext/` + `packaging/qemu/virtio-fs-wsm/wsm-probe-pci.c`, written, device compiled in the QEMU tree,
  never run), then the real client. Disk budget: the QEMU rebuild needs ~7.5 GB, the overlay ~2.5 GB; C: must stay above 12 GB (it was at 6 GB during this session, so the build
  tree and overlay were deleted).

## Design A, first end-to-end results (own kext + shared-memory device), 2026-12-09

Pieces, all in this branch: `src/wsm-fs-client/` (WsmFsClient.kext: IOKit PCI driver + VFS "wsmfs" speaking FUSE over shared memory; ~5,000 lines, written
by a subagent, built and loaded in the dev VM), `packaging/qemu/virtio-fs-wsm/wsm-fs-pci.c` (QEMU device: 32 slots in a 128 MiB host-RAM BAR, scanner +
workers calling `wsmfuse.dll`), `src/wsm-fs-kext/wsm_fs_proto.h` (wire contract), `src/wsm-probe-kext/` + `wsm-probe-pci.c` (the measurement probe).

**Probe (experiment 2/3), real numbers from the Mac:** one VM exit (MMIO read) 15 us; doorbell + MSI interrupt + thread wake round trip 34 us median
(p99 0.3 ms); doorbell + spin on shared memory 15 us; **pure shared-memory polling round trip 0.2 us**; guest copy out of the host-RAM BAR 5 GB/s (16 MiB),
write 6-9 GB/s. So the ~0.3 ms per request of Apple's virtio-fs client is Apple's driver, not an unavoidable VM cost.

**First run of the real client against a Windows folder** (dev VM, volume is `local`, ssh works):

| | Apple virtio-fs | NFS (old server) | **wsmfs kext** (first version) | local APFS |
|---|---|---|---|---|
| cold read, 128 MB `dd bs=1m` | 12 MB/s | 80 MB/s | **243 MB/s** | 410-470 |
| `gbench` seq read / write (64 MB) | 9-18 / 8-16 | 80 / 63 | **510 / 209** | 410-470 / 180-300 |
| cold `stat` of 3000 files | 2.5-3.6k/s | 892/s | 2.3k/s (5.8k/s with host polling) | 83-120k/s |
| `git status`, 473-file repo, cold / warm | | | 1.1 s / 0.6-0.8 s | 0.66 s / 0.07 s |
| `find` 500 files, `ls -lR` | | | 127 ms, 104 ms | 15 ms |

Host side measured: the Windows backend takes **121 us on average per request** (QEMU device log), more than the whole transport; that is the next thing to fix (metadata
cache fed by ReadDirectoryChangesW, cheaper opens), together with leases so the guest can keep long attribute TTLs. Known open items: mmap/pagein is only "lite" (git no longer
crashes but the first `git status` after boot took 27 s to 3 min once: cold first touch of a fresh repo through Defender and macOS indexing, to be investigated), writes are
write-through, no symlinks/xattrs, no unmount/EBUSY stress tests yet. Wake-up handshake `IRQ_IF_WANTED` (interrupt only when the guest is about to sleep) is implemented on both sides.

### Design A after the host metadata cache (same day, dev VM, kext defaults host_poll=1, spin 300 us, ttl 5 s)

Host side (`src/wsm-virtiofs/src/fuse_server.cpp`) now answers LOOKUP/GETATTR/READDIR(PLUS) from a per-directory cache filled by one `FindFirstFileEx` enumeration and kept
coherent by a `ReadDirectoryChangesW` watcher (own changes are applied in place and their echo ignored), reuses open handles (`hcache`), and closes handles on a helper thread
(closing a written file makes the antivirus scan it: milliseconds). Host-only micro benchmark (`tests/wsm_virtiofs_bench.cpp`, no VM): file lookup 504 -> 5.6 us, getattr 78 -> 0.5 us,
open 9.2 ms -> 58 us, 60-entry readdirplus 23 ms -> 0.18 ms, 1 MiB read 9 ms -> 0.83 ms.

| in the Mac (dev VM) | Apple virtio-fs | NFS (old server) | **own kext** | local APFS |
|---|---|---|---|---|
| seq read (gbench, 64 MB, no cache) | 9-18 MB/s | 80 | **670 MB/s** | 410-470 |
| seq write | 8-16 | 63 | **221 MB/s** | 180-300 |
| cold read 128 MB `dd bs=1m` | 12 | 80 | **240-640 MB/s** (varies with Windows file cache) | |
| warm stat | 3k/s | 152k | **76,000/s** | 83-120k |
| directory walk | | 1.2k | **33,000 files/s** | 258k |
| create files | 175-230/s | 173 | 363/s | 2.1-3.6k |
| delete files | ~800/s | 148 | **2,510/s** | 6-8k |
| read small files (just created) | 600/s | 12k warm | 660/s | 15-20k |
| `find` 500 files | | | 49 ms | 18 ms |
| `git status`, 473 files, warm | | | 0.64 s | 0.27 s |
| `git status`, first time on freshly created files | | | 28-41 s | 0.7 s |

Round trip as the VFS sees it (`ttl=0`, one GETATTR per `stat`): **66 us** with host polling + 300 us guest spin, 500-600 us when the guest sleeps and waits for the
interrupt (the sleep/wake path, IOWorkLoop + msleep, is slow: next fix), 143 us doorbell + spin.

What limits it now, measured with the per-opcode log in the QEMU device (`wsm-fs:` lines in qemu stderr): the first open/read of a file Windows has not scanned yet (Defender real-time
protection, 10-100 ms per file; native Python shows the same on fresh files) and file creation (~0.8 ms). An antivirus exclusion for the shared folder removes the first-touch cost
(needs admin: not done). Still to build: change notifications to the guest (so TTLs can be long), faster sleep/wake path, symlinks, full cluster-I/O mmap, real-VM integration/installer.

## Result: the native shared folder runs on the real Mac (2026-12-09)

The Windows folder `C:\Users\itztr\MacShare` is mounted in the Mac at `/Volumes/Windows` by our own kernel extension (`WsmFsClient.kext`, loaded at boot through OpenCore, SIP on)
over a shared-memory PCI device (`wsm-fs-pci` in a patched QEMU) served by `wsmfuse.dll`. No network, no sync, one copy; Windows keeps native access.

Measured on the real Mac (`tools/storage-bench/gbench.py`, 128 MB / 1000 files, plus `dd`):

| | Apple virtio-fs | NFS (old server) | **wsmfs (real Mac)** | local APFS |
|---|---|---|---|---|
| seq read | 9-18 MB/s | 80 | **564 MB/s** | 410-470 |
| seq write | 8-16 | 63 | **214 MB/s** (256 MB `dd`: 576) | 180-300 |
| warm stat | 3k/s | 152k | **113,000/s** | 83-120k |
| create / delete files | 175-230 / ~800 | 173 / 148 | 377 / 709 (up to 575 / 1,880) | 2.1-3.6k / 6-8k |
| dir walk | | 1.2k | 12-33k files/s | 258k |
| `git status` warm / clone / commit (dev VM, 300-470 files) | | | 0.42 s / 3.2 s / 0.17 s | 0.22 s |

Works: reads/writes, mmap, rename (POSIX, also over open files), symlinks (marker files), execute bits (side table), no `._` files (xattrs discarded by default), Windows-side changes visible in
< 1 s (watcher -> invalidation ring, 60 s cache TTL), `git init/clone/commit/checkout/status`, stress (parallel readers/writers, busy unmount, forced unmount) without panics.
Not done: hard links; first access to files Windows Defender has not scanned yet costs 10-100 ms each (an admin script `real-mac/defender-exclude.ps1` removes that); creates are
~0.4-0.8 ms each on the Windows side; Spotlight indexes the volume once after mount.

Install / uninstall (reversible; scripts in `packaging/qemu/virtio-fs-wsm/real-mac/`): `install-real-mac.ps1 -Folder <windows folder>` renames `qemu\current` to `current.orig` and
puts the patched QEMU (+ `wsmfuse.dll`) in `current`, adds the device to `vm.toml` (backup `vm.toml.pre-wsmfs`), backs up `opencore.qcow2` (`opencore.qcow2.pre-wsmfs`), injects the kext
into the Mac's OpenCore image and installs `/usr/local/libexec/{mount_wsmfs,wsmfs-mount.sh}` + LaunchDaemon `com.wsm.wsmfs.mount` (mounts at every boot). The kext injection must
run once the Mac has fully booted (it failed once right after boot: re-run the guest part). `uninstall-real-mac.ps1` restores everything. To share another folder, re-run the install with `-Folder`.

### All Windows drives on the Mac (drives mode, 2026-12-09)

`wsm-fs-pci,...,root=*` (or `root=*:C,D`) makes the export root virtual: its children are the fixed drive letters (`/Volumes/Windows/C`, `/D`, ...), reached at the same native speed as a single folder.
Protection: on the system drive `Windows`, `Program Files`, `Program Files (x86)`, `ProgramData`, `$Recycle.Bin`, `System Volume Information` and `Recovery` are read-only for the Mac;
everything else follows what the Windows user may do. File-change events are watched per drive root (noisy system paths and temp/cache folders are filtered out; overflow is announced at most once a second).
The real Mac runs in this mode now (`root=*` in vm.toml). To narrow it, edit `root=` in `vm.toml` (a folder path, `*:C`, or `*`) and restart the Mac, or re-run `install-real-mac.ps1 -Folder <...>`.
Note that this lets software in the Mac read and write your Windows user data (documents, browser profiles, SSH keys): use `*:` plus read-only if that is not wanted.

### Managing the shared folders in WSM Manager (WinUI) (2026-12-09)

The Manager's **Files** page (WinUI app, `src/wsm-manager-winui`) has a section "Windows folders in macOS (full speed)": add a folder or drive (path, optional name, read/write or read-only),
share all drives, remove entries, make one read-only, and two switches: protect the Windows system folders, and make everything read-only. The page talks to `wsmd` (`GET/POST /api/wsmfs`),
which writes `runtime\config\wsmfs.conf` (one setting per line: `all_drives=1`, `protect_system=1`, `read_only=0`, `share=Name|C:\path|rw|ro`, `protect=C:\path`); the file server inside QEMU
(`wsmfuse.dll`, started with `root=@<that file>`) re-reads it within about a second, restarts its change watchers and tells the Mac to drop its caches: no remount, no restart of macOS.
Tested live: adding two shares changed `/Volumes/Windows` in the Mac within 3 seconds; invalid lines are rejected by the API. Only the WinUI Manager is touched; the WebView2 page is no longer used
(`WsmManager.exe` starts only the WinUI app). Spotlight indexing is switched off on the share by the mount script (indexing a whole drive loaded the Mac).

## Mac files in Explorer (macfs)

The other direction: your Mac folders as a drive in Windows Explorer (`M:` by default), at native speed, with no network and no copy. It replaces the old
"WSM Mac" folder (`wsmfs.exe`, Cloud Files over SFTP), which WSM no longer starts. Design, config keys and status states: `docs/mac-in-windows.md` ("Contracts").
How it works in one line: `wsm-macfs.exe` (a WinFsp file system, next to `wsmd.exe`, run by WSM as you, not as administrator) asks the Mac over the free tail
of the `wsm-fs-pci` shared memory (`rev=on` in `vm.toml`); the `WsmMacFS` daemon on the Mac answers with the logged-in user's permissions.

Requirements:
- **WinFsp** on Windows (an MSI, admin once): `winget install -e --id WinFsp.WinFsp` or https://winfsp.dev/rel/. WSM never installs it for you.
- **Full Disk Access** for the Mac daemon, once (and again after the daemon is rebuilt): on the Mac, System Settings > Privacy & Security >
  Full Disk Access > turn on WsmMacFS (if missing: +, then `/Library/Application Support/WSM/WsmMacFS.app`). Without it, Desktop, Documents
  and Downloads stay closed.
- The native shared folder (`install-real-mac.ps1`) already installed: macfs uses the same device.

Install / uninstall (scripts in `packaging/qemu/virtio-fs-wsm/real-mac/`, run them yourself in a normal PowerShell; they never elevate):
- `install-macfs.ps1 [-Bundle C:\wsmq\bundle]`: checks WinFsp; stops the Mac; copies `wsm-macfs.exe` next to `wsmd.exe`; updates QEMU if the bundle has
  one and checks that it knows `rev=on`; adds `,rev=on` to the `wsm-fs-pci` line of `vm.toml` (backup `vm.toml.pre-macfs`); writes a default
  `runtime\config\macfs.conf`; starts the Mac; injects the updated kext and installs the daemon (`install-macfsd.sh`, `sudo -n`); restarts the Mac once;
  then retires the old WSM Mac folder (`wsmfs.exe unmount` + `unregister`: nothing on the Mac is touched, the folder keeps plain local leftovers).
- `uninstall-macfs.ps1`: stops the service and removes `wsm-macfs.exe`, removes the daemon from the Mac, takes `rev=on` out of `vm.toml`. WinFsp and
  `macfs.conf` stay.
- Optional: Defender scans every Mac file opened through the drive. `defender-exclude.ps1 -Folder M:\` (elevated, once) skips that, at the cost of
  no on-access scanning of those files.

Use: WSM Manager > **Files** > "Mac files in Explorer": status, Start/Stop, Open, the drive letter or an empty folder, Mac home / whole Mac disk /
read-only switches, extra Mac folders (name, Mac path, read-only), "Hide Mac system files", "Start automatically" (WSM then starts it once per
macOS run; Stop keeps it stopped until the next one), and Save. The service applies a saved change within a second. API: `GET /api/macfs`,
`POST /api/macfs/config|start|stop|open` (`/api/files/*` are aliases kept for older callers).

Troubleshooting by the status shown:

| Status | What to do |
|---|---|
| WinFsp missing | Install WinFsp (above), then press Start. |
| Not installed | Run `install-macfs.ps1`. |
| The VM has no reverse channel | `rev=on` is missing in `vm.toml`: run `install-macfs.ps1`, then restart macOS. |
| VM off | Nothing: the drive comes back when macOS starts (it shows "not connected" meanwhile). |
| Mac daemon not answering | Wait a minute after macOS starts; if it stays, restart the Mac or run `install-macfs.ps1` again. |
| Full Disk Access needed | On the Mac: System Settings > Privacy & Security > Full Disk Access > turn on WsmMacFS. |
| Nobody logged in | Log in on the Mac (or set `user=` in `macfs.conf`). |
| Mount failed | The drive letter is taken or the folder isn't empty: pick another one and Save. |
| WSM runs as administrator | Restart WSM normally: a drive made by an elevated process is invisible to Explorer. |
