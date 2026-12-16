# System Integrity Protection (SIP) in the macOS VM

WSM can turn System Integrity Protection off **inside the macOS virtual machine**. Windows is never touched: the
setting lives in the VM's own boot loader (OpenCore, `opencore.qcow2`).

- Manager: **Settings > Mac > Security > System Integrity Protection**.
- Command line: `wsm sip status|on|off`.
- Daemon: `GET/POST /api/settings/macos`.
- In the Mac: `wsmg sip status [--json]|off|on`.

The default for new installs is **off**, but WSM changes nothing in the VM until the user has chosen once. The
Manager shows the pros and cons (below) the first time it opens Settings > Mac settings, and again before every
change. `wsm sip on|off` counts as a choice.

## Why

With SIP on, launchd ignores `launchctl disable` for Apple's own jobs and refuses `launchctl bootout` with error
150 ("Operation not permitted while System Integrity Protection is engaged"). So WSM's trim (`wsmg trim`,
`wsm-trim.sh`) cannot keep Spotlight's helpers (corespotlightd, spotlightknowledged) and many system jobs from
starting at every boot. It freezes the Spotlight helpers with SIGSTOP after each start instead, and they use CPU
until the first connect.

With SIP off, the trim:
- disables those jobs and boots them out for real, at every connect;
- reruns in full once after SIP changes, so the system jobs SIP made it skip (listed as "SIP kept: ..." in its
  output) are disabled too.

SIP on keeps the SIGSTOP fallback, unchanged.

## What the user is told (the Manager's dialog)

With SIP off:
- WSM can really switch off Apple background jobs it does not need (Spotlight indexing, Siri and suggestions,
  analytics and others). With SIP on, macOS starts many of them anyway, so WSM can only pause them after each
  start. This lowers idle CPU use, mostly in the first minutes after macOS starts.
- Tools such as launchctl, dtrace and debuggers work on Apple's own processes, and protected folders outside the
  sealed system volume can be changed.
- Some kernel extensions and boot-loader setups need it.

What the user gives up:
- Malware or a faulty script inside the VM could change protected parts of macOS. The sealed system volume itself
  stays read-only.
- Some apps and Apple services may refuse to run or behave differently with SIP off (for example some
  copy-protected media, Apple Account features or security-sensitive apps).
- The VM is no longer in Apple's default security state, and the user is responsible for what runs in it. A macOS
  update or `csrutil` in macOS Recovery can turn SIP back on.

The change applies after macOS is fully shut down and started again.

The dialog's buttons are "Turn off SIP" and "Keep SIP on", and the safe one is the default. Pressing Escape saves
nothing.

## The value: `csr-active-config` = 0x67

OpenCore writes `NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > csr-active-config` (4 bytes, little endian) at
every boot. `wsmg sip` also lists the key under `NVRAM > Delete` for the same GUID, so OpenCore replaces the value
already in the firmware's NVRAM (`OVMF_VARS.fd`), and it holds on a cold start too. A restart from inside macOS also
goes through OpenCore, so it applies the change as well.

"Off" is **0x67** (`67000000` in the plist); "on" is `00000000`. The bits are from xnu `bsd/sys/csr.h`:

| Bit | Name | In 0x67 | Why |
|---|---|---|---|
| 0x001 | `CSR_ALLOW_UNTRUSTED_KEXTS` | yes | unsigned kexts load (kext experiments) |
| 0x002 | `CSR_ALLOW_UNRESTRICTED_FS` | yes | **the one this is for**: SIP's file protection, the launchd protection of Apple's jobs (disable, bootout) and TCC.db's protection depend on it |
| 0x004 | `CSR_ALLOW_TASK_FOR_PID` | yes | debuggers can attach to Apple's processes |
| 0x008 | `CSR_ALLOW_KERNEL_DEBUGGER` | no | |
| 0x010 | `CSR_ALLOW_APPLE_INTERNAL` | no | switches on Apple-internal behaviour; never wanted |
| 0x020 | `CSR_ALLOW_UNRESTRICTED_DTRACE` | yes | dtrace on system processes |
| 0x040 | `CSR_ALLOW_UNRESTRICTED_NVRAM` | yes | `nvram` can write protected variables |
| 0x080, 0x100 | device configuration, any recovery OS | no | |
| 0x200, 0x400 | unapproved kexts, executable policy override | no | |
| 0x800 | `CSR_ALLOW_UNAUTHENTICATED_ROOT` | **no, refused** | the sealed system volume stays sealed and authenticated, so macOS updates keep working |

0x67 is what `csrutil disable` set before Big Sur. The `03080000` / `67080000` values seen in OpenCore guides add
0x800, which is only needed to boot a modified (unsealed) system volume; WSM never does that, and `wsmg sip`
refuses it. 0x2 alone may be enough for launchd, but that is not verified. `wsmg sip off --value 0x2` sets it for
an experiment.

On macOS 11+ (Tahoe included), `csrutil status` reports 0x67 as a custom configuration, not as plain "disabled".
The first line reads "unknown (Custom Configuration)" or "disabled", depending on the version, and the list below
it shows "Filesystem Protections: disabled". The trim treats either form as SIP off.

## Pieces

- **In the Mac**: `src/wsm-guest-agent/grants/wsm-sip.sh`, run by `wsmg sip`, which does the `sudo -n` itself.
  - It mounts the OpenCore ESP. It tries the partition labelled OPENCORE first, then any EFI partition holding
    `EFI/OC/config.plist`, and retries the mount.
  - Before each edit it backs up `config.plist` to `/Library/WSM/sip-backups` (the last 5 are kept), writes the
    change and checks it with `plutil -lint`. A failed edit puts the file back (exit 9).
  - It retries a busy unmount.
  - No OpenCore is exit 8, with `{"opencore":false,...}` under `--json`. No passwordless sudo is exit 3.
  - `status --json` prints one line:
    `{"opencore":true,"configured":"off","configured_value":"0x00000067","running":"on","running_value":"0x00000000","restart_needed":true,"csrutil":"..."}`.
    "configured" is what OpenCore will set; "running" is what this boot runs with (NVRAM). Each is
    `on|off|custom`, where custom is any other non-zero value.
  - The same script keeps the unattended-grants route (`--relax`/`--restore`, [unattended-grants.md](unattended-grants.md)).
    A `--restore` after `wsmg sip off` keeps the user's off.
- **wsm-trim.sh**: reads what the boot runs with from `csrutil status` (the "running" state). Off: disable and
  bootout of the Spotlight jobs. On: SIGSTOP. Both run at every connect, before the up-to-date check.
  `/Library/WSM/trim-sip` records the SIP state of the last full trim.
- **wsmd**: stores the setting and applies it in the guest with `wsmg sip off|on` (details below).
- **Manager**: `Sip` in `src/wsm-manager-winui/MacSettings.cs` and the Security group of `MacSettingsSection` (Settings page).

## Daemon and command line

The model is `src/wsm-runtime/include/wsm/macos_sip.hpp`, tested in `tests/bus/wsm_sip_settings_tests.cpp`.

**Settings.** `runtime\config\macos.json` holds `{"sip":"off"|"on","sip_acknowledged":bool}`. The default is
off / false. While `sip_acknowledged` is false, wsmd never changes SIP in macOS. The same file also holds
`"transparency"`, the visual effects setting ([glass.md](glass.md)); saving either setting keeps the other, and the
GET/POST answers below carry a `transparency` object too.

**`GET /api/settings/macos`** returns:

```
{"ok":true,"sip","sip_acknowledged","guest":<wsmg sip status --json>|null,"restart_needed","pending","problem","note"}
```

While macOS runs, it reads the guest live.

**`POST /api/settings/macos`** takes exactly `{"sip":"on"|"off"}`; anything else is a 400. It:
1. stores the choice and sets `sip_acknowledged`;
2. if macOS runs, calls `wsmg sip on|off` and then `wsmg sip status --json`;
3. answers with the GET shape.

The route runs outside the API lock, because a change can wait about a minute on the guest.

**`problem`** is one of: `not_running`, `checking`, `no_opencore`, `no_sudo`, `no_wsmg`, `payload_too_old`,
`unreachable`, `edit_failed`, `failed`. For `no_wsmg` and `payload_too_old`, run a guest update.

**At guest connect.** About 15 s after the connect-time trim, on its own thread, wsmd compares the guest's
configured value with the setting. If the user has chosen and the two differ, it runs `wsmg sip on|off`, with a
60 s timeout. A value someone set by hand in macOS ("custom") is never replaced at connect, only by an explicit
POST. Each change or failure is logged as one line ("macOS SIP: ...") in `logs\runtime.log`.

**Restart.** `restart_needed` means OpenCore's value differs from the one this boot runs with. wsmd never restarts
macOS itself. `/api/vm/status` carries `"sip":{"restart_needed":bool,"pending":bool}`, so the `/api/events` state
event tells the Manager. `pending` means the choice is not in macOS's OpenCore config yet: macOS is off, or the
apply has not run.

**CLI.**
- `wsm sip [status] [--json]`: the setting, whether it was chosen, the guest's configured and running values, and
  whether a restart is needed.
- `wsm sip on|off [--json]`: makes the choice. If a restart is needed, it says "Fully shut down and start macOS to
  apply (wsm stop, then wsm start)".
- Exit codes: 0 ok (also when macOS is not running), 1 the guest could not be read or changed, 2 usage, 4 wsmd
  not running.

## Undo

- `wsm sip on`, or the Manager's switch, then fully shut down macOS and start it again.
- In the Mac: `wsmg sip on`, then restart.
- If macOS does not start: in Windows, `python scripts/wsm-oc-csr.py --image oc.raw --set 0x0` on a raw copy of
  `opencore.qcow2` (see [unattended-grants.md](unattended-grants.md)), or restore a backup from
  `/Library/WSM/sip-backups`.
- Restoring a restore point also restores OpenCore's config ([snapshots.md](snapshots.md)), and with it the
  SIP value it had.

## Not verified (needs a Mac)

Tested only with mocks (`tests/guest/test-sip.sh`, `tests/guest/test-wsmg.sh`, `tests/bus/wsm_sip_settings_tests.cpp`, the Manager's unit tests). wsmd's Windows-only wiring and the WinUI page were not compiled here. Not yet seen on macOS 26:
- that 0x67 is enough for `launchctl bootout` of Apple's jobs;
- the exact `csrutil status` text for 0x67;
- `nvram -x` output for `csr-active-config`. The plain `%XX` form is parsed as a fallback.
