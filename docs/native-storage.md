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

## Design F in progress: virtio-fs for real

Gate results (2026-12-09): macOS `AppleVirtIOFS` matches a standard virtio-fs device (virtio id 26, PCI vendor 1af4), and
`virtiofs.util` auto-mounts a share by tag, the way Apple's own VMs get "My Shared Files". Nothing in the guest needs installing.

Pieces:

| Piece | Where | State |
|---|---|---|
| FUSE server for a Windows folder (lookup, attrs, read/write, create, mkdir, rename, unlink, readdir/readdirplus, statfs, truncate, times) | `src/wsm-virtiofs/` | built, 100+ assertions in `tests/wsm_virtiofs_tests.cpp` pass; framed TCP daemon `wsm-virtiofsd` smoke-tested |
| QEMU device `virtio-fs-wsm-pci` forwarding FUSE requests over a chardev | `packaging/qemu/virtio-fs-wsm/` | source only, **not compiled** |
| Rebuilt reims QEMU with that device | needs MSYS2 CLANG64 + Rust + the reims-vgpu repo (~1.4 GB of sources, ~10 GB total with toolchain; C: has 17 GB free) | not started |
| Boot the Mac with it | needs one VM restart and the rebuilt qemu pointed at by the VM, no installed binary replaced | not started |

Known gaps in the server: no symlinks / hard links / xattrs (ENOSYS), requests served one at a time, no change notifications
to the guest (1 s attribute timeout instead), Linux errno values on the wire (unknown whether Apple's client expects Darwin ones).
