# Unattended TCC grants (Screen Recording, Accessibility, Post Event, Full Disk Access)

> The SIP switch this page describes (`wsm-sip.sh`, `scripts/wsm-oc-csr.py`, `wsmg sip`) is held back
> from the merge into main pending the owner's decision; `wsm-grants.sh` and the fallback routes are included.

Status: guest scripts implemented and tested on Linux with mocked macOS tools
(`tests/guest/test-grants.sh`, `test-sip.sh`, `test_fat_csr.py`). **Nothing here has run in a macOS guest
yet.** The Windows host side (the sequence below) is to be written by the host agent. Never run any of
this on a real Mac: `wsm-sip.sh` only edits WSM's own OpenCore disk and refuses to run without one.

## What has to be granted

ONE client: `/Users/wsm/bin/wsm-agent`, the single signed executable (`com.wsm.agent`) whose modes `winshot`, `apps`,
`notify`, `netwatch`, `winbus` and `guest` are every compiled WSM module that needs a permission
([guest-bundle.md](guest-bundle.md), "One executable"). Before it, four programs held nine grants.

| Client (path, signed "WSM Dev Signing") | Service | Used by mode | Why |
|------------------------------------------|---------|--------------|-----|
| `/Users/wsm/bin/wsm-agent` | `kTCCServiceScreenCapture` | `winshot`, `apps` | per-window capture (`docs/per-window-capture.md`), `wsmg ui screenshot` |
| `/Users/wsm/bin/wsm-agent` | `kTCCServiceAccessibility`, `kTCCServicePostEvent` | `winshot`, `apps`, `guest` | `TYPE` (Unicode text input), `PLACE` (Windows Snap/Maximize set the Mac window's frame directly, [window-resize.md](window-resize.md)), window buttons, menu bar mirroring, `wsmg ui` for agents ([agents.md](agents.md)), CGEvent injection in the legacy port mode |
| `/Users/wsm/bin/wsm-agent` | `kTCCServiceSystemPolicyAllFiles` (Full Disk Access) | `notify` | reads usernoted's database ([guest-notifications.md](guest-notifications.md)) |

The old names (`~/bin/wsm_winshot`, `wsm_notify`, `wsm_apps`, `/usr/local/bin/wsm-guest-agent`) are forwarding shell scripts
and hold no grants: TCC looks at the real executable of the process, so LaunchAgents and `wsmg` exec `wsm-agent` itself.
Check what the executable has with `~/bin/wsm-agent self-check` (Screen Recording, Accessibility, Post Event) and
`~/bin/wsm-agent notify check` (Full Disk Access). Changing from the old four helpers to `wsm-agent` needs these grants once
for the new path (the old rows stay in TCC.db until revoked; `wsm-grants.sh --revoke` removes the ones it inserted).

The list is `src/wsm-guest-agent/grants/grants.conf`. All four services are stored in the **system**
database `/Library/Application Support/com.apple.TCC/TCC.db` (since macOS 11).

TCC stores, per row, the client's designated requirement (`csreq`). With an ad-hoc signature that is a
cdhash, so every rebuild silently loses the grant. `grants/wsm-signing.sh` creates a self-signed
"WSM Dev Signing" identity once (dedicated keychain, works over ssh) and `grants/wsm-sign-file.sh` signs
with it; the requirement becomes `identifier "<id>" and certificate leaf = H"<sha1>"` and survives
rebuilds. `wsm-grants.sh` refuses unsigned clients.

## Options considered

| Option | Works unattended? | Cost / risk | Verdict |
|--------|-------------------|-------------|---------|
| (a) Insert rows into TCC.db | Only while SIP's filesystem protection is off (the system TCC.db is SIP-protected; Full Disk Access is not enough for it) | Needs (b) or (e) for one boot | **Primary, with (b)** |
| (b) SIP off through OpenCore `csr-active-config` | Yes: WSM owns the boot loader; the value is applied by OpenCore at every boot | Two reboots; SIP relaxed for one boot only, then restored | **Primary** |
| (c) PPPC configuration profile | No. TCC payloads are only honoured from a user-approved MDM enrollment (UAMDM); manual installs are rejected. Screen Recording can never be granted by profile (only `AllowStandardUserToSetSystemService`). Enrollment approval is itself a UI click | Running an MDM server for a VM | Rejected |
| (d) A guest job that clicks "Allow" | Needs Accessibility to click: the very grant it is supposed to make (chicken and egg). The **host**, however, can click through QMP (no guest permission needed) | Fragile, depends on System Settings layout and the admin password prompt | **Fallback** (host-driven UI, already proposed in `windows-integration-roadmap.md`) |
| (e) Recovery Terminal one-shot (as Reims-Go does) | Yes: WSM already types into Recovery Terminal during provisioning (`provisioner.cpp`); `csrutil disable` there, or `csrutil enable --without fs` | Recovery round trip (~3 min), Cmd+R timing is flaky (provisioner retries 4x); OpenCore may overwrite the value if its config lists `csr-active-config` under NVRAM > Delete | Second fallback |
| Remote Login "Allow full disk access for remote users" | Grants FDA to sshd's children (a UI toggle in Sharing) | FDA only, and for every ssh command: too broad | Rejected |

## Primary route: one SIP-relaxed boot

```
host                                   guest (ssh wsm@, sudo -n)
----                                   -------------------------
1. copy grants/ scripts to the guest
2. wsm-grants.sh --status        --->  rows missing? (exit 0, prints "granted"/"no row" per row)
3. wsm-sip.sh --relax            --->  mounts the OPENCORE ESP, backs up config.plist, sets
                                       NVRAM.Add.<GUID>.csr-active-config = 67000000, adds the name
                                       to NVRAM.Delete.<GUID>, lints, unmounts
4. reboot (shutdown -r now), wait for ssh + desktop
5. wsm-grants.sh --grant         --->  checks TCC.db is really writable, backs it up (sqlite .backup),
                                       builds INSERTs from PRAGMA table_info(access), csreq from
                                       codesign -d -r- | csreq -b, inserts, restarts tccd
6. wsm-sip.sh --restore          --->  csr-active-config back to the value saved in step 3 (00000000)
   (ALWAYS, also when 5 failed)
7. reboot, wait for ssh + desktop
8. wsm-grants.sh --verify        --->  starts `wsm-agent winshot check` / `wsm-agent notify check` as one-off
                                       LaunchAgents (TCC attributes them to the binary, not to sshd)
```

`csr-active-config` bits (xnu `bsd/sys/csr.h`): `0x1` untrusted kexts, `0x2` unrestricted FS, `0x4`
task_for_pid, `0x8` kernel debugger, `0x10` Apple internal, `0x20` unrestricted DTrace, `0x40` unrestricted
NVRAM, `0x80` device configuration, `0x100` any recovery OS, `0x200` unapproved kexts, `0x400` executable
policy override, `0x800` unauthenticated root. Writing TCC.db needs `0x2`. The default is `0x67`
(`0x1|0x2|0x4|0x20|0x40`, the classic "disabled" value) because TCC's protection of its own database is
documented as lifted only with SIP disabled; `--value 0x2` is worth trying first on the owner's guest
(test plan). `0x800` is refused: the sealed system volume stays sealed. In the OpenCore config the value
is 4 bytes little endian: `0x67` = `<data>ZwAAAA==</data>`.

Why `NVRAM > Delete`: OpenCore's `NVRAM > Add` does not overwrite a variable that already exists in the
firmware's NVRAM (OVMF_VARS.fd) unless the same name is listed under `Delete` for that GUID. The script
adds it; it is harmless to keep.

### Host requirements (for the Windows side)

H1. **When**: after provisioning has installed and signed the helpers (`wsm-signing.sh`, `build-notify.sh`,
    winshot built and signed with `wsm-sign-file.sh ... com.wsm.agent`), and again whenever
    `--status` reports a missing row (e.g. after a helper moved). Ask the user once (Manager): "WSM will
    restart macOS twice to give its helpers Screen Recording, Accessibility and Full Disk Access." Store
    the answer; never run the sequence without it.

H2. **Copy** `src/wsm-guest-agent/grants/` to `~/Library/Caches/WSM/grants/` in the guest (`copy_to_guest`,
    like `wsm-trim.sh`). Run everything as `sudo -n sh ~/Library/Caches/WSM/grants/<script> ...` over the
    normal ssh (`guest_exec`). Log all output to `logs\grants.log`.

H3. **Persist the step** in `runtime\config\guest\grants-state.json` before each step:
    `{"step": "relaxing|relaxed|granting|restoring|restored|verified|failed", "attempt": n, "last_exit": c,
    "time": "..."}`. On every WSM start, if the step is `relaxed`, `granting` or `restoring`, go straight
    to step 6 (restore + reboot) before anything else. SIP must never stay relaxed because WSM crashed.

H4. **Sequence and exit codes**

| Step | Command | Success | On failure |
|------|---------|---------|------------|
| 2 | `wsm-grants.sh --status` | exit 0; every grant line ends in `granted` -> stop, nothing to do | treat as "missing" |
| 3 | `wsm-sip.sh --relax` | exit 0 | 8 = no OpenCore config -> fallback UI route; 9 = edit failed (file restored) -> fallback; 3 = sudo missing -> report |
| 4 | `sudo -n shutdown -r now`, then wait for the desktop probe `READY` (`desktop_probe_command`) | within 10 min | timeout -> step 6 via QMP power cycle only if ssh never returns; report |
| 5 | `wsm-grants.sh --grant` | exit 0 | 4 = still not writable (SIP value not applied, or 0x2 not enough: retry once with `wsm-sip.sh --relax --value 0x67`... then fallback); 5 = schema changed -> fallback; 6 = helper missing/unsigned -> rebuild/sign, retry |
| 6 | `wsm-sip.sh --restore` | exit 0 (always run) | retry 3x; then show a persistent warning "macOS security setting could not be restored" with a button that retries |
| 7 | reboot + wait | `READY` | as step 4 |
| 8 | `wsm-grants.sh --verify` | exit 0 and `wsm-agent winshot` HELLO `perm=granted ax=granted` | 7 = some helper still denied -> fallback UI for that service only |

H5. **Timeouts**: each script call 120 s; reboots 10 min (20 min for emulated runtimes, as the login wait
    already does). Pause idle handling (`no-autopause`) for the whole sequence.

H6. **Rollback offered in Settings**: "Remove WSM's macOS permissions" runs relax -> reboot ->
    `wsm-grants.sh --revoke` -> restore -> reboot (same state machine; `--revoke` deletes exactly the rows
    WSM inserted, listed in `/Library/WSM/grants/applied`). `--restore-backup` puts back the TCC.db copy
    taken before the very first grant (last resort).

H7. **Offline variant** (guest does not boot or has no ssh): with the VM stopped,
    `qemu-img convert -O raw opencore.qcow2 oc.raw`, `python scripts/wsm-oc-csr.py --image oc.raw --set 0x67`
    (or `--set 0` / `--restore-orig`), `qemu-img convert -O qcow2 oc.raw opencore.qcow2.new`, keep the old
    file until the VM boots. The C++ side can port the ~150 lines it needs (GPT lookup, FAT read, in-place
    replace in `scripts/wsm_fat.py`) or run the Python script when Python exists; the in-guest route is
    preferred. Restore points (`restore_manager.cpp`) already snapshot `opencore.qcow2` and `OVMF_VARS.fd`.

## Fallback route: host drives System Settings (no SIP change)

Already outlined in `windows-integration-roadmap.md` ("Unattended TCC grants (proposal)"). Guest
support: `wsm_winshot check --request` triggers the prompts; open the right pane with
`open "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"`
(`Privacy_Accessibility`, `Privacy_AllFiles`), then QMP keyboard navigation and the account password
(`runtime_password.cpp`). Must be screenshot/template based like `setup_assistant.cpp`, and skipped when
`--status` shows the row already granted. Last resort: a one-line hint in the Manager.

## Second fallback: Recovery

During provisioning WSM is already in Recovery Terminal (`wsm-offline-setup.sh`). Typing
`csrutil enable --without fs` (or `csrutil disable`) there has the same effect as step 3, without editing
OpenCore, but only if WSM's OpenCore config does not force `csr-active-config` (check with
`wsm-sip.sh --status`: "configured csr-active-config: not set" means Recovery's value is used). Restoring
needs a second Recovery visit (`csrutil enable`), so the OpenCore route is preferred.

## Known limits and risks

- **Unverified on macOS 26**: whether `0x2` alone makes the system TCC.db writable for root (if not, the
  default `0x67` should), and whether tccd accepts rows inserted while it runs (the script restarts it).
- macOS 15+ shows a periodic "... is accessing your screen, continue to allow?" confirmation for apps
  using the legacy capture API, and the "bypass the system private window picker" prompt
  (`per-window-capture.md`). Rows in TCC.db do not suppress those. Using ScreenCaptureKit (`--sck`) is
  the expected fix; untested.
- A major macOS upgrade keeps TCC.db but may migrate its schema: the script reads the schema each time
  and refuses unknown required columns (exit 5) instead of guessing.
- Two reboots per grant run (~2-4 minutes on a fast host).
- The SIP relaxation affects only the guest VM, for one boot, and is restored automatically; while it is
  relaxed nothing but WSM's own scripts run (the host pauses app launches for the sequence).
