# wsm-macfsd: the Mac side of "Mac files in Explorer"

`wsm-macfsd` is the Mac daemon of the reverse channel described in `docs/mac-in-windows.md`. Windows asks; this
daemon answers. It runs as root under launchd and serves the Mac's own files through shared memory of the
`wsm-fs-pci` device. There is no networking.

- **Transport.** It opens the kext's user client on `WsmFsPCI` (`src/wsm-fs-kext/wsm_fs_uc.h`) and maps the reverse
  region. It waits for the interrupt (WAIT) and rings the doorbell (KICK).
- **Serving.** `macfs_guest` takes requests from the ring and runs them on 8 worker threads through `macfs_server`
  (FUSE over POSIX).
- **Identity.** Workers act as the Mac user (`pthread_setugid_np`), so macOS checks every access as that user. They
  never act as root. The user is `user=` from the Windows settings, or else whoever is logged in at the console.
  - If nobody is logged in, the daemon serves only `/` as "Macintosh HD", read-only, as `nobody`. It sets the
    `NO_USER` status bit.
  - If the user changes, the daemon starts new workers. If only the exports change, it swaps the server.
- **Settings.** The daemon reads the settings from the shared header every 500 ms (`home`, `disk`, `read_only`,
  `folder`, `user`).
  - Bad settings: the daemon keeps what it serves, sets `CONFIG_BAD` and puts the reason in the status message.
  - Good settings: it applies them and acknowledges them.
- **Change feed.** One FSEvents stream covers the exports and invalidates the caches on Windows.
  - Lost events, a moved root, or more than 2000 events at once give one "drop everything" event.
  - The daemon's own writes are not echoed back.
- **Full Disk Access probe.** The daemon checks Full Disk Access at start and then every 60 s. Without it, it sets
  `NEED_FDA` and puts the fix in the status message. WSM on Windows shows that message.
- **What it never does.** It never enters wsmfs, network or devfs mounts, and xattrs are off.

| File | What |
|---|---|
| `macfsd_main.c` | daemon: attach/retry, settings, console user, status, shutdown |
| `macfsd_iokit.c` | user client: open, INFO, map (copyback, then write-combine, then default cache), WAIT, KICK, ENABLE |
| `macfsd_fsevents.c` | FSEvents stream on a dispatch queue |
| `macfsd_user.c` | console user, per-thread uid/gid, Full Disk Access probe |
| `macfsd_core.c` | portable logic (plan, status text, event translation), tested on Linux by `src/wsm-macfs/tests/test_macfsd_core.cpp` |
| `macfs_server.c`, `macfs_guest.c` | FUSE server and guest end of the ring (stage 1) |
| `app/Info.plist` | bundle `com.wsm.macfsd` (`WsmMacFS.app`, background only) |
| `com.wsm.macfsd.plist` | LaunchDaemon (KeepAlive, ThrottleInterval 10, log `/var/log/wsm-macfsd.log`) |
| `install-macfsd.sh`, `uninstall-macfsd.sh` | run by you on the Mac with `sudo` |

## Needs

- macOS 13 or later (built and meant for macOS 26, x86_64). SIP stays on.
- `WsmFsClient.kext` with the reverse-channel user client (`WsmFsRevUserClient`).
- QEMU started with `wsm-fs-pci,...,rev=on` (stage 2).
- Without the reverse channel, the daemon logs the reason once and retries every 10 s.

## Build

The daemon is built on a Mac over ssh, like the kext. Nothing is installed by the build. Run this from Git Bash on
Windows:

```
src/wsm-macfs-daemon/build.sh            # ssh host "wsmdev" (the dev VM); or: build.sh wsm
```

Output: `$TEMP/wsm-macfsd-out/WsmMacFS.app.tgz`. It contains `WsmMacFS.app`, `install-macfsd.sh`,
`uninstall-macfsd.sh` and `com.wsm.macfsd.plist`.

- Compiler flags: `clang -O2 -Wall -Wextra -Werror`.
- Frameworks: IOKit, CoreFoundation, CoreServices and SystemConfiguration.
- Signing: the app is ad-hoc signed (`codesign -s -`).

## Install (on the Mac, by you)

Copy the package to the Mac, for example `scp "$TEMP/wsm-macfsd-out/WsmMacFS.app.tgz" wsm:/tmp/`. Then run this in
Terminal on the Mac:

```
cd /tmp && tar -xzf WsmMacFS.app.tgz && sudo ./install-macfsd.sh
```

The script installs or updates the daemon, and it is safe to run again.
1. It stops a running copy.
2. It installs the app to `/Library/Application Support/WSM/WsmMacFS.app` (root:wheel).
3. It installs the job to `/Library/LaunchDaemons/com.wsm.macfsd.plist` (root:wheel 644).
4. It starts the daemon with `launchctl bootstrap system`.

The scripts never ask for a password themselves. If they are not started with `sudo`, they print "run with sudo" and
stop.

macOS may show a "Background Items Added" notice. The item can be checked in System Settings > General > Login Items
& Extensions.

### Full Disk Access (once, and again after every rebuild)

Without Full Disk Access, Desktop, Documents, Downloads, Mail and other protected folders fail. The WSM Files page
says so.

1. Open System Settings > Privacy & Security > Full Disk Access.
2. If WsmMacFS is already listed from an older build, select it and click **-**.
3. Click **+** and press Cmd+Shift+G. Type `/Library/Application Support/WSM/WsmMacFS.app`, click Open, and turn it on.
4. Run `sudo launchctl kickstart -k system/com.wsm.macfsd`. Otherwise the daemon notices within a minute.

The app is ad-hoc signed, so macOS ties the grant to this exact build. After a rebuild, the old entry can still look
"on" but no longer applies. Remove it and add the app again.

## Check

```
sudo launchctl print system/com.wsm.macfsd     # state = running, pid, last exit code
tail -f /var/log/wsm-macfsd.log                # attach, cache mode, exports, settings, Full Disk Access, user changes
```

A good start logs these lines:
- `reverse channel mapped: 56 MiB, cache mode copyback, interrupt MSI`;
- `serving 1 export(s) [Home] as uid 501`.

On Windows, `wsm-macfs-probe info` shows the guest fields:
- the guest epoch and heartbeat moving;
- `guest_status` with SERVING (bit 0);
- `guest_info` such as `wsm-macfsd 1.0.0; exports Home; cache copyback`. It never contains the user name.

Other checks:
- **Change feed.** Touch a file in the home folder on the Mac. Explorer shows it at once.
- **User switch.** Log out on the Mac. The log shows "nobody is logged in", and Windows shows "Macintosh HD"
  read-only.

The log is written only on changes. It is not rotated; delete it if it ever matters.

## Uninstall

```
sudo ./uninstall-macfsd.sh
```

This stops the daemon and removes the app and the job. It keeps the log and the Full Disk Access entry. To remove that
entry, use the System Settings list or run `sudo tccutil reset SystemPolicyAllFiles com.wsm.macfsd`.
