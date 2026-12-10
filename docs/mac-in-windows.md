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
| 3 | Kext user client + `wsm-macfsd` daemon | **written; portable logic tested on Linux, macOS code syntax-checked only; needs your Mac build** |
| 4 | `wsm-macfs.exe` (WinFsp) | **written; mapping/config tested on Linux, Windows code compiled with mingw-w64 against WinFsp headers; needs your MSVC build** |
| 5 | WinUI Files page, wsmd API, install scripts, docs | **written; wsmd mingw syntax-checked, unit tests pass; WinUI and scripts not built or run** |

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
- `wsm-macfs.exe loopback <windows folder> --mount <X: or a folder that does not exist yet>`: development mode. It serves
  a Windows folder through the same client and WinFsp code (the existing `FuseServer`, called directly) and needs no VM.
- `wsm-macfs.exe check`: prints whether WinFsp is installed and whether the shared region exists.

**Exit codes**

| Code | Meaning |
|---|---|
| 0 | stopped normally |
| 2 | usage error |
| 3 | WinFsp missing |
| 4 | another instance runs |
| 5 | mount failed |
| 6 | bad config (reserved: a bad line is reported in the status `error` and skipped, so the service still runs) |

**Config file** `<WSM root>\runtime\config\macfs.conf`: UTF-8, one `key=value` per line. Comments are whole lines
starting with `#` (wsmd's validator refuses text after a value). The service re-reads the file within about a second
when it changes; a missing file means the defaults.

```
# wsmd starts the service when the Mac runs (0: only by hand)
enabled=1
# a drive letter D: to Z:, or a folder that does not exist yet (WinFsp creates it)
mount=M:
# the Mac user's home as "Home"
home=1
# the whole Mac disk ("/") as "Macintosh HD"
disk=0
# everything read-only
read_only=0
# extra folders: Name|absolute Mac path|rw or ro (repeatable, at most 30)
folder=Projects|/Users/Shared/Projects|rw
# hide .DS_Store, ._*, .Spotlight-V100, ...
hide_mac_files=1
# Mac short name to act as; empty = whoever is logged in on the Mac
user=
```

- `home`, `disk`, `read_only`, `folder` and `user` are passed unchanged to the Mac daemon (`macfs_parse_config`).
- `mount` and `hide_mac_files` are used on Windows only. A change of `mount`, `read_only` or `hide_mac_files` remounts;
  a change of the Mac keys only restarts the Mac side (Explorer windows stay open).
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

### wsmd ↔ WSM Manager

| Endpoint | What |
|---|---|
| `GET /api/macfs` | `installed`, `winfsp`, `running` (mutex held, status fresh, pid alive), `rev_device` (`rev=on` in vm.toml), `mac_running`, `elevated`, `custom`, `config` (file text or defaults), `start_error`, `status` (the status file, or null) |
| `POST /api/macfs/config` | body = the whole file; validated, then written atomically; 400 with `error` if refused |
| `POST /api/macfs/start` | starts `wsm-macfs.exe run` un-elevated; waits up to 3 s and turns an early exit code into `start_error` |
| `POST /api/macfs/stop` | `wsm-macfs.exe stop`; autostart then holds off until the next VM run |
| `POST /api/macfs/open` | opens the mount in Explorer |
| `/api/files/status`, `/start`, `/stop`, `/open` | the old names, kept as aliases |

Autostart: when `enabled=1`, WinFsp is installed, wsmd is not elevated and the Mac runs, once per QEMU process, with a
30 s back-off after a failed start. It never stops the service when the VM stops (the drive stays, answering "device not
connected"). Quitting WSM stops it.

## Stage 3: the Mac side

### Kext (`src/wsm-fs-client/WsmFsRevUserClient.*`, `WsmFsPCI.*`, version 1.1.0)

- `start()` reads FEATURES/ROFF/RSIZE once, before the interrupt and the forward channel exist. An old QEMU (or
  `rev=off`) reads 0 and is never written. The result is the IORegistry property `WsmFsReverse`.
- One user client at a time, root only. Every register write on its behalf holds a lock and checks a "stopped" flag that
  `stop()` sets first, so nothing touches the device after stop begins; the BAR mappings live until the last reference.
- The interrupt filter acknowledges exactly the bits it saw (INTx) and wakes WAIT through a generation counter; WAIT asserts
  its wait before re-reading the counter, so a wake-up cannot be lost. Without an interrupt source ENABLE keeps
  `RCTRL.IRQ` off and INFO reports kind 0: the daemon polls (100 ms latency).
- The memory is a sub-range descriptor of exactly `[72 MiB, 128 MiB)` of BAR1. The forward channel is unchanged.

### Daemon `wsm-macfsd` (`src/wsm-macfs-daemon/`)

- A root LaunchDaemon (`com.wsm.macfsd`, `/Library/Application Support/WSM/WsmMacFS.app`). It attaches to the kext,
  serves requests with 8 workers, and takes the served user's identity per thread (`pthread_setugid_np`; uid 0 refused).
  So the Mac's own permission checks apply, as if that user opened the file.
- The served user is the console user, or `user=`. Nobody logged in and no `user=`: only `/` read-only as nobody
  (`GS_NO_USER`). A user change restarts the guest end (new epoch); an export change swaps the server only.
- FSEvents over the exports' real paths feed the change ring; long paths and bursts collapse to SUBTREE events.
- Extended attributes are off by default (the server answers ENOSYS).
- A bad config keeps the last good exports and sets `GS_CONFIG_BAD` with the reason in `guest_msg`.

### Full Disk Access (one time)

macOS protects Desktop, Documents, Downloads, Mail, Photos and similar folders even from root. Without approval those
folders answer "access denied" from Windows, and the Files page shows "Full Disk Access needed".

1. On the Mac: System Settings > Privacy & Security > Full Disk Access.
2. Press +, press Cmd+Shift+G, type `/Library/Application Support/WSM/WsmMacFS.app` and add it; make sure it is switched on.
3. Restart the daemon: `sudo launchctl kickstart -k system/com.wsm.macfsd` (or reboot the Mac).

The daemon is signed ad hoc, so macOS asks again after every rebuild of it.

### Build and test (on the dev VM first, then the real Mac)

1. Kext: `src/wsm-fs-client/build.sh` (checks every KPI import), inject with the existing OpenCore steps, boot. Check
   `ioreg -l | grep WsmFsReverse` is `Yes` with a `rev=on` QEMU and `No` with an old one.
2. Daemon: `src/wsm-macfs-daemon/build.sh`, then `sudo ./install-macfsd.sh` on the Mac. `log show --predicate
   'process == "wsm-macfsd"' --last 5m` should show the attach and the exports.
3. Kext edge cases: open the user client as non-root (refused), a second daemon (refused), `kill -9` the daemon during
   traffic, then let launchd restart it.
4. From Windows: `wsm-macfs-probe info` shows `session: VALID` and the guest info.

## Stage 4: `wsm-macfs.exe` (`src/wsm-macfs/src/`)

| File | Role |
|---|---|
| `win_host.*` | opens the region and events QEMU created; watches the QEMU pid; clock without sleep time |
| `winfsp_fs.*` | the WinFsp volume over `FuseClient` |
| `service_main.cpp` | `run`, `stop`, `loopback`, `check`; config reload; status file |
| `fs_mapping.*`, `service_config.*` | portable, tested on Linux (`test_mapping`) |

Behaviour Windows users see:

- **Names**: case-insensitive and case-preserving; characters Windows forbids are shown escaped as `％XX` (the same scheme
  as the old Cloud Files folder); names that are not valid UTF-8 are not shown.
- **Attributes**: a file the Mac user cannot write is read-only; dotfiles and files with the Finder's hidden flag are
  hidden; read-only is never shown on folders. Toggling read-only changes the Mac's write bits; toggling hidden changes
  the Finder flag. Creation, modification and access times map both ways.
- **Permissions**: the Mac decides. Windows shows one ACL (you, SYSTEM, Administrators); ACL changes are accepted and ignored.
- **Symlinks**: reparse points. Relative links inside one export and absolute links into an export can be followed;
  others show as links Windows cannot follow. `mklink` on the drive creates a Mac symlink.
- **Locks**: byte-range locks and share modes apply among Windows programs only; the Mac does not see them.
- **Deleting is permanent** (no Recycle Bin on this drive). A folder that holds only hidden Mac files (`.DS_Store`) can be
  deleted.
- **Caching**: attributes and listings are cached until the Mac's change feed says otherwise (the kernel's own cache is
  1 s and is dropped by the same feed). Explorer windows update when files change on the Mac.
- **Offline**: the drive stays while the service runs; with the VM off, opening it says the device is not connected.

Build (Windows, after installing WinFsp with its "Developer" feature):

```
cmake -S . -B build -DWSM_BUILD_MACFS=ON
cmake --build build --config Release --target wsm-macfs wsm-macfs-probe
```

Test without the VM first: `wsm-macfs.exe loopback C:\some\folder --mount Q:` and use Q: in Explorer (copy files in and
out, rename, delete, `mklink`, read-only and hidden attributes). Then with the VM: `wsm-macfs.exe run --config
<root>\runtime\config\macfs.conf --status %TEMP%\macfs.json`, open M: and measure:

- Targets: large file copy from M: (hundreds of MB/s), `dir /s` of a big folder twice (the second run should
be served from caches), editing a file on the Mac while its folder is open in Explorer (the window updates within a
second).

## Stage 5: WSM Manager, wsmd, scripts

- Files page: the "Mac files in Explorer" card (state, one-line action, Start/Stop/Open, settings) replaces the old
  "WSM Mac" tile. The legacy web UI is unchanged.
- wsmd: the endpoints above; it no longer starts `wsmfs.exe`.
- `packaging/qemu/virtio-fs-wsm/real-mac/install-macfs.ps1` (run it yourself; nothing elevates): checks WinFsp, the bundle
  and the `wsm-fs-pci` device, then installs the service, a QEMU that knows `rev=on`, the updated kext and the daemon,
  sets `,rev=on`, writes the default `macfs.conf`, and unregisters the old "WSM Mac" Cloud Files folder (the Mac's data
  is untouched; `%USERPROFILE%\WSM-Mac` is left for you to delete). `uninstall-macfs.ps1` reverses it.
- Not done yet: the release packaging (`wsm-setup`) does not ship `wsm-macfs.exe`; `wsmfs.exe` is still shipped but no
  longer started. Some older docs still say "file provider".
