# Mac files in Explorer (native, no network)

Status: in progress on `feature/mac-in-windows`. It replaces the "WSM Mac" folder (`src/wsm-files`, `wsmfs.exe`: Cloud
Files over SFTP, 10-14 MB/s, about 13 ms per file).

## Decision (ADR)

**Context.** WSM already has a fast shared-memory channel between Windows and the Mac: the `wsm-fs-pci` QEMU device.
BAR1 is a 128 MiB window of host RAM, and 32 slots carry FUSE requests from the Mac kext to `wsmfuse.dll`. It measures
564 MB/s and 113k stat/s. Each request goes *Mac → Windows*. Explorer needs the opposite direction. It must be
native-class (hundreds of MB/s, tens of thousands of stat/s warm), with no network, no sync engine and no second copy
of the data.

**Decision.**
1. **The same device, a reverse channel.** The free tail of BAR1, `[72 MiB, 128 MiB)`, becomes a second, independent
   ring set: Windows asks, the Mac answers. The layout and rules are in `src/wsm-fs-kext/wsm_fs_proto.h` ("REVERSE
   CHANNEL").
   - Header (4 KiB, one writer per field), request ring, completion ring, 256-entry change-event ring, then 24 slots
     with the forward geometry (1 MiB + 64 KiB each way).
   - Ring entries are `seq<<32 | slot`. Windows owns the slots. Completion may come in any order, and a stale `seq` is
     ignored.
   - REG_ID stays version 1: old kexts see nothing new. New registers are `FEATURES`, `RCTRL`, `RDOORBELL`, `ROFF` and
     `RSIZE`, and `IRQ_STATUS` becomes write-1-to-clear (bit0 forward, bit1 reverse). The reverse bit is raised only
     after `RCTRL.IRQ` is set.
2. **Zero copy on Windows.** QEMU backs the reverse region with a named file mapping (`Local\WSM-MacFS`, using
   `memory_region_init_ram_ptr`). The Windows service maps the same pages. QEMU only forwards doorbells and interrupts
   (named events). Data goes straight from the Mac's `pread()` into the page that WinFsp copies to the caller.
3. **Sessions that survive anything.** The session is valid iff `ready == 1 && host_ack == guest_epoch && guest_ack ==
   host_epoch`.
   - Only Windows resets the rings, and only after the Mac acknowledged quiescence. Quiescence means that no worker
     reads a request area any more, so a WRITE can never copy bytes from a reused slot into a Mac file.
   - The Mac daemon picks a random epoch at every start. A device reset bumps `dev_epoch`.
   - Heartbeats: a silent peer (3 s, measured without sleep time) makes requests fail at once instead of hanging
     Explorer.
4. **Mac side: `wsm-macfsd`.** It is a root LaunchDaemon in an ad-hoc-signed app bundle, so that it can hold Full Disk
   Access. It talks to the kext through a new IOKit user client on `WsmFsPCI`, which maps the region, waits for the
   interrupt and rings the doorbell.
   - Workers run with the console user's uid/gid (`pthread_setugid_np`), so Mac permissions apply unchanged.
   - Listings use `getattrlistbulk`. xattrs are off. Nothing is followed through a symlink.
   - It never enters `wsmfs`/network/devfs mounts. This prevents the loop in which Windows sees the Mac, which sees
     Windows.
   - FSEvents feeds the change-event ring.
   - A missing Full Disk Access is reported (status bit plus message) and shown in WSM.
5. **Windows side: `wsm-macfs.exe` on WinFsp.** WinFsp was chosen over Dokan (slower, less maintained), ProjFS (a
   placeholder copy, not live) and Cloud Files (the old design: hydration, a sync engine).
   - Path-based, with a case-insensitive attribute and listing cache that the Mac's change feed invalidates.
   - Names that Windows cannot show are escaped with U+FF05 + hex, as wsmfs already did. Symlinks are reparse points.
   - Mac metadata files are hidden.
   - WinFsp is GPLv3 with a FLOSS exception. WSM (Apache-2.0) links it dynamically, which is allowed.
6. **Protocol.** FUSE 7.31 framing and Linux errno, so the existing `FuseServer` can answer the same client in loopback
   tests. There are also three WSM opcodes, negotiated in INIT (`flags2` bit 31):
   - `LOOKUP_PATH` resolves a whole path in one round trip;
   - `READDIRX` returns a listing plus attributes without taking references;
   - `GETATTRX` adds birth time and BSD flags.

**Consequences.**
- One more kernel interface on the Mac (the user client). It is small and defensive: root only, one client at a time,
  and it maps a sub-range of BAR1 only.
- WinFsp must be installed on Windows (an MSI, which needs admin once). Defender scans files opened through the drive.
  Drive letters made by an elevated process are not visible to the non-elevated Explorer, so the service runs
  un-elevated.
- The Mac must grant Full Disk Access once (re-approve after a rebuild of the ad-hoc-signed daemon).
- Until the guest daemon runs, the drive shows "not connected" instead of stale data.

## Stages

| Stage | What | State |
|---|---|---|
| 1 | Protocol, ring library, Mac server core, Windows client core, tests | **done, tested on Linux** |
| 2 | QEMU device: reverse registers, shared mapping, doorbells | **written, compile-checked; needs your build** |
| 3 | Kext user client + `wsm-macfsd` daemon | pending |
| 4 | `wsm-macfs.exe` (WinFsp) | pending |
| 5 | WinUI Files page, wsmd API, install scripts, docs | pending |

### Stage 1: what exists and how it is checked

- `src/wsm-fs-kext/wsm_fs_proto.h`: reverse-channel layout, registers, rules, WSM opcodes, layout `static_assert`s.
  The forward layout is unchanged.
- `src/wsm-macfs/include/wsm_rev_ring.h`: header-only C primitives (rings, events, session, sleep handshake), shared by
  QEMU, the daemon and the client.
- `src/wsm-macfs-daemon/macfs_server.{h,c}`: FUSE server over POSIX (macOS and Linux).
  `src/wsm-macfs-daemon/macfs_guest.{h,c}`: the guest end of the channel (dispatcher, workers, epochs, heartbeat,
  events).
- `src/wsm-macfs/src/`: `name_codec` (Mac ↔ Windows names), `rev_client` (the host end of the channel),
  `fuse_client` (a path-based FUSE client with caches and forget accounting).
- Tests in `src/wsm-macfs/tests/`:
  - `test_ring`: FIFO, wrap, full, corrupt rings, sessions, device reset, event overflow, and a 200k-request threaded
    out-of-order stress.
  - `test_name_codec`: escapes, canonical decoding, reserved names, a 20k-name round-trip fuzz, paths, folding.
  - `test_server`: the server driven by the real client, plus raw requests: read-only exports, refused names, symlinks
    that point outside an export, forget accounting, and a truncated/corrupted-request fuzz.
  - `test_loopback`: client → ring → guest threads → server over a temp directory. It covers attach in either order,
    two daemon restarts, a service re-attach and a device reset, all under verified read/write traffic, plus a dead
    guest, a slow guest with orphaned slots, configuration, status and change events.

  They run on Linux with gcc and clang, under ASan/UBSan, and the loopback test under TSan.
- Compile-checked only: the client sources with mingw-w64 (`x86_64-w64-mingw32-g++ -std=c++20`), and the MSVC branch of
  `wsm_rev_ring.h` (clang in MSVC mode). MSVC itself has not built it yet.

Run them (Linux, macOS or WSL):

```
cmake -S src/wsm-macfs -B build-macfs -DWSM_MACFS_SANITIZE=ON
cmake --build build-macfs -j
ctest --test-dir build-macfs --output-on-failure
```

On Windows the library builds with the rest of WSM only when `-DWSM_BUILD_MACFS=ON`; the tests need POSIX and are not
built there.

### Stage 2: the QEMU device (`packaging/qemu/virtio-fs-wsm/wsm-fs-pci.c`)

New device properties: `rev=on` (default off) and `rev-name=` (default `Local\WSM-MacFS`). With `rev=off`, the device
is the same as before. The one difference is that `IRQ_STATUS` is now write-1-to-clear: the current kext writes 1, which
clears exactly the forward bit, as before.

With `rev=on`:
- **Split BAR1.** BAR1 becomes a container:
  - `[0, 72 MiB)` stays QEMU RAM (forward slots and the notify ring);
  - `[72 MiB, 128 MiB)` is a view of the named file mapping `rev-name`, created with a DACL for this user, SYSTEM and
    Administrators and a medium integrity label (so a non-elevated `wsm-macfs.exe` can open it even if QEMU is
    elevated).
- **Initialisation.** QEMU initialises the region's geometry at creation and at every device reset (the Mac rebooted:
  `dev_epoch` + 1, guest fields cleared).
- **Reuse of a surviving mapping.** A mapping that survived a previous QEMU, because the Windows client kept it open, is
  reused with its host fields kept.
- **Events.** `<rev-name>.ToGuest`, set by the Windows client, raises the interrupt with `IRQ_STATUS` bit 1. This happens
  only while the guest set `RCTRL.IRQ`, so an old kext never sees it. A guest write to `RDOORBELL` sets
  `<rev-name>.ToHost`.
- **One QEMU per name.** The mutex `<rev-name>.Owner` ensures it; a second VM with the same name fails to start, with a
  clear message.
- **New registers:** `FEATURES`, `RCTRL`, `RDOORBELL`, `ROFF` and `RSIZE`.

Checked here:
- The file compiles against the exact QEMU revision of the build (reims `vendor/qemu` 4571bc5, QEMU 11.1.90), with
  QEMU's own warning flags plus `-Werror -Wextra`, using gcc and clang. Linux was used with a stand-in for the Windows
  API.
- The Windows-API part compiles with the mingw-w64 headers.
- It has not been built for Windows or run.

`wsm-macfs-probe.exe` (in `src/wsm-macfs/tools`, built with `-DWSM_BUILD_MACFS=ON`) shows the region read-only. It never
attaches. Commands: `info`, `watch [seconds]`, and `kick` (sets the doorbell once).

How to test (dev VM first; the real VM's disk is never written by the dev VM):

1. Copy the sources and rebuild QEMU (Git Bash):
   `packaging/qemu/virtio-fs-wsm/copy-device-sources.sh <WSM worktree>`, then
   `packaging/qemu/virtio-fs-wsm/rebuild-qemu-incremental.sh`.
2. Stop the real VM. Then start the dev VM with the device and a separate name:
   `DEVVM_QEMU=<new qemu-system-x86_64.exe> DEVVM_EXTRA="-device;wsm-fs-pci,dll=<wsmfuse.dll>,root=<folder>,rev=on,rev-name=Local\WSM-MacFS-dev,addr=0x9" pwsh -File devvm.ps1`.
3. Regression check: inside the dev Mac, the existing Windows share (`/Volumes/Windows`) still mounts and works at the
   same speed.
4. `wsm-macfs-probe --name Local\WSM-MacFS-dev info`:
   - geometry ok;
   - the QEMU pid is "running";
   - `dev_epoch` ≥ 1;
   - guest fields 0 (there is no daemon yet).
5. Reboot the dev Mac, then run `info` again: `dev_epoch` went up.
6. Start a second QEMU with the same `rev-name`: it must refuse to start ("another VM already serves ...").
7. `kick` must report "no" for the guest doorbell: nothing on the Mac listens yet. QEMU must not raise anything, because
   `RCTRL.IRQ` is 0.

Then the same on the real VM: add `,rev=on` to the `wsm-fs-pci` line in `vm.toml`. It changes nothing for the Mac until
stage 3.

## Contracts between the parts

### Kext ↔ daemon

`src/wsm-fs-kext/wsm_fs_uc.h`: the user client type, selectors (INFO, WAIT, KICK, ENABLE) and the memory type.

### Windows service `wsm-macfs.exe` ↔ wsmd / WSM Manager

The executable is installed next to `wsmd.exe`.

**Command line**
- `wsm-macfs.exe run --config <path> --status <path> [--name Local\WSM-MacFS]`
  - Runs until stopped, as one instance per user session (named mutex `Local\WSM-MacFS.Service`).
  - It must run un-elevated: a drive letter mounted by an elevated process is invisible to Explorer.
- `wsm-macfs.exe stop`: asks the running instance to unmount and exit (named event `Local\WSM-MacFS.Stop`), waiting up
  to 10 s.
- `wsm-macfs.exe loopback <windows folder> --mount <X: or empty folder>`: development mode. It serves a Windows folder
  through the same client stack (existing `FuseServer` behind an in-process ring) and needs no VM.
- `wsm-macfs.exe check`: prints whether WinFsp is installed and whether the shared region exists.

**Exit codes**

| Code | Meaning |
|---|---|
| 0 | stopped normally |
| 2 | usage error |
| 3 | WinFsp missing |
| 4 | another instance runs |
| 5 | mount failed |
| 6 | bad config |

**Config file** `<WSM root>\runtime\config\macfs.conf`: UTF-8, one `key=value` per line, `#` for comments. The service
re-reads it within about a second when it changes.

```
enabled=1                      # wsmd starts the service when the Mac runs (0: only by hand)
mount=M:                       # a drive letter "X:" or an existing empty folder
home=1                         # the Mac user's home as "Home"
disk=0                         # the whole Mac disk ("/") as "Macintosh HD"
read_only=0                    # everything read-only
folder=Projects|/Users/Shared/Projects|rw   # extra folders: Name|absolute Mac path|rw or ro (repeatable)
hide_mac_files=1               # hide .DS_Store, ._*, .Spotlight-V100, ...
user=                          # Mac short name to act as; empty = whoever is logged in on the Mac
```

- `home`, `disk`, `read_only`, `folder` and `user` are passed unchanged to the Mac daemon (`macfs_parse_config`).
- `mount` and `hide_mac_files` are used on Windows only. A change of `mount` remounts.
- Defaults when the file is missing: `enabled=1, mount=M:, home=1, disk=0, read_only=0, hide_mac_files=1`.

**Status file** (`--status`, normally `<WSM root>\runtime\state\macfs-status.json`): rewritten atomically (temp file +
rename) every second and on every change.

```json
{"version":1,"pid":1234,"updated_ms":1765400000000,
 "state":"live","mount":"M:","mounted":true,"read_only":false,"exports":["Home"],
 "guest":{"status":1,"serving":true,"need_fda":false,"no_user":false,"config_bad":false,"message":"","info":"wsm-macfsd 1.0"},
 "stats":{"requests":0,"bytes_read":0,"bytes_written":0,"cache_hits":0,"sessions":1},
 "error":""}
```

`state` is one of the following:

| State | Meaning |
|---|---|
| `live` | requests flow |
| `no_guest` | the VM runs but the Mac daemon does not answer |
| `offline` | no shared region: the VM is off, or `rev=on` is missing |
| `resetting` | a new session is starting |
| `winfsp_missing` | WinFsp is not installed |
| `mount_failed` | the drive could not be mounted (`error` says why) |
| `stopping` | the service is shutting down |

A status file older than 5 s, or a dead `pid`, means the service is not running.

**WinFsp detection**: registry `HKLM\SOFTWARE\WOW6432Node\WinFsp`, value `InstallDir`, and the file
`<InstallDir>\bin\winfsp-x64.dll`.
