# Mac Mode: dedicating this PC to macOS

"Mac Mode" is the setup where the owner has decided this physical PC should behave as
a macOS machine: WSM boots, the macOS guest fills the screen (see
[desktop-mode.md](desktop-mode.md)), and Windows gets out of the way as far as the
owner wants it to. This document covers the two things the owner asked for that touch
Windows itself — **Microsoft Defender** and the **Desktop Window Manager (DWM)** — and
the policy under which WSM is willing to touch them.

## Policy (supersedes the old "Defender and DWM cannot be touched" rule)

The earlier rule was absolute: never touch Defender or DWM. That was the right default
for a shared or managed machine. It is replaced here — for a PC the owner controls and
has explicitly opted in on — by these conditions, all of which must hold:

1. **Opt-in.** Nothing here runs unless the owner asks for it with an explicit flag.
   Defaults change nothing.
2. **Reversible.** Every change records what it did and has a one-command undo. No
   change may leave the PC unbootable or without a documented recovery path.
3. **Consent at the point of action.** The disruptive steps print exactly what they
   will do and require a typed confirmation.
4. **Scoped where possible.** Protection is dropped only for the Mac-Mode account /
   session, not machine-wide, so a normal login stays protected.
5. **No bypassing a safety gate.** Where Windows puts a deliberate human-only gate in
   the way (Tamper Protection), WSM stops and tells the owner to flip it themselves. It
   does not script around it.
6. **Honest about residual risk.** The trade-offs are written down, not buried.

Anything that cannot meet 2 and 5 is documented as a manual, owner-performed step, not
automated by WSM.

---

## A. Microsoft Defender

**Goal:** stop Defender's file-scan filter from taxing the guest's disk I/O, and
(optionally) stop real-time scanning while the machine is being used as a Mac.

**Tool:** [`scripts/Set-MacModeDefender.ps1`](../scripts/Set-MacModeDefender.ps1).
Run elevated. `-Action Status` (default) changes nothing.

### Two layers, smallest blast radius first

1. **Exclusions — safe, recommended, applied by `-Action Apply`.**
   The VM store folder and the `qemu-system-x86_64.exe` / `wsmd.exe` processes are added
   to Defender's exclusion lists (`Add-MpPreference -ExclusionPath/-ExclusionProcess`).
   The guest's constant reads and writes to its disk image are no longer scanned on
   every touch — the first touch of a file stops costing the 10–100 ms Defender filter
   hit. **This reduces protection nowhere else on the machine** and is Microsoft's own
   advice for virtualization hosts. Keep it even if you keep Defender fully on.

   ```powershell
   .\scripts\Set-MacModeDefender.ps1 -Action Apply
   ```

2. **Scoped real-time off — opt-in, `-DisableRealtime`.**
   With `-DisableRealtime -MacAccount <name>`, two scheduled tasks are installed:

   * at **logon of the Mac-Mode account**, real-time, behaviour, script and
     network-file monitoring are turned **off** (`Set-MpPreference`);
   * at **every system boot**, they are turned back **on**.

   So a normal boot always starts protected, and protection is dropped only while the
   Mac-Mode account is actually logged on. Nothing is patched or force-killed.

   ```powershell
   .\scripts\Set-MacModeDefender.ps1 -Action Apply -DisableRealtime -MacAccount MacMode
   ```

   The script requires you to type `DISABLE` to confirm (unless `-Yes`).

### Tamper Protection is your job, not the script's

`Set-MpPreference` only sticks if **Tamper Protection is off**. Tamper Protection is a
UI-only toggle on purpose (Windows Security → Virus & threat protection → Manage
settings → Tamper Protection). If it is on, `-DisableRealtime` **refuses and tells you
to turn it off yourself**. WSM will not bypass, spoof or script around that gate — doing
so is exactly the behaviour the gate exists to stop, and it would make this tooling
indistinguishable from malware. Turn it off deliberately, run the script, done.

### What the script will NOT do, and why

The spec floated a stronger option: set the Defender **services**
(`WinDefend`, `WdNisSvc`, `WdNisDrv`, `Sense`) to `Start=4` through a Safe-Mode helper
(`bcdedit /set safeboot minimal` → RunOnce writes the service `Start` values → revert
safeboot). `Set-MacModeDefender.ps1` does **not** do this, on purpose:

* **No extra VM speed.** The disk-I/O cost comes from the real-time file-scan filter,
  which the exclusions and the per-session real-time toggle already remove. Killing the
  services as well buys the guest nothing more.
* **Wrong scope.** It disables Defender machine-wide and across every account, not just
  Mac Mode — the opposite of condition 4.
* **Windows fights it.** Tamper Protection and Windows Update re-arm these services;
  you would be in a running battle, and a half-reverted state is worse than either end.
* **Boot-loop risk.** Automating a `bcdedit safeboot` reboot into Safe Mode and back,
  unattended, is the single most likely way in this whole feature to leave the PC in a
  state the owner can't easily get out of — violating condition 2.

If you nevertheless want the services off, do it yourself, deliberately, with a Windows
recovery USB to hand, and keep a note of the original `Start` values
(`WinDefend`/`Sense` = 2, `WdNisSvc` = 3, `WdNisDrv`/`WdFilter` = typically 0/1 — read
them with `Get-ItemProperty HKLM:\SYSTEM\CurrentControlSet\Services\<name> Start`
*before* you change anything). This is out of WSM's scope by policy, not by capability.

### Security trade-off (please read)

* While real-time protection is off, the Mac-Mode account has **no live malware
  defence**. Do **not** use the Mac-Mode Windows account for web browsing, email, or
  installing Windows software. Treat it as an appliance that only runs the VM; do that
  on the guest macOS instead.
* **Keep the exclusions even with Defender on** — they are safe and they are most of the
  win.
* **Windows may re-enable real-time protection on its own** (Windows Update, periodic
  Tamper Protection enforcement, "no antivirus detected" remediation). That is expected.
  The logon task re-applies the off-state next time the Mac-Mode account signs in; if
  you need it off *now*, log the account out and back in.

### Undo

```powershell
.\scripts\Set-MacModeDefender.ps1 -Action Uninstall
```

Removes the scheduled tasks, re-enables all monitoring now, and removes the exclusions
the script added (tracked in `C:\ProgramData\WSM\mac-mode\defender-undo.json`). It then
reminds you to turn Tamper Protection back on.

---

## B. The Desktop Window Manager (DWM)

**Goal (as asked):** get DWM's compositor off the Mac display path so the guest's
frames reach the panel with the least possible overhead.

**Short answer:** you do **not** need to disable or replace DWM to get there, and doing
so would break WSM's windowed integration and risk the whole OS. The right move is a
dedicated fullscreen presenter that bypasses DWM *composition* while leaving DWM
running. The reasoning follows, grounded in the actual code.

### Finding: WSM has two display paths, with opposite DWM dependence

1. **Seamless / rootless path** — `src/wsm-compositor/src/compositor.cpp`.
   Each Mac window is its own borderless HWND created `WS_EX_NOREDIRECTIONBITMAP`, drawn
   through **DirectComposition**: `DCompositionCreateDevice`, `IDCompositionDevice`,
   `IDCompositionTarget`, `IDCompositionVisual`, and `CreateSwapChainForComposition` per
   window, with `dcomp_device->Commit()` presenting.
   **DirectComposition *is* a DWM-backed API.** If DWM is not running, DirectComposition
   does not work, and this entire path — Mac apps appearing as individual Windows
   windows, with Alt-Tab, Snap and taskbar thumbnails — goes dark. So **this path cannot
   run without DWM**, full stop. There is no "bypass"; the feature is built out of the
   thing you would be removing.

2. **Fullscreen desktop path** — `src/wsm-runtime/src/desktop_window.cpp`.
   The whole macOS desktop in one HWND. This one does **not** use DirectComposition: it
   already uses a flip-model swap chain on the HWND
   (`CreateSwapChainForHwnd`, `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `BufferCount = 2`,
   `MakeWindowAssociation(... DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES)`).
   Today that HWND is still composed by DWM (borderless fullscreen), but it is exactly
   the code that can be promoted to a path DWM does not touch.

Mac Mode is the fullscreen scenario, so path 2 is the one that matters here — and it is
already 90% of the way to a no-DWM-composition presenter.

### Recommended design: bypass DWM composition, don't kill DWM

Rather than remove DWM (which would kill path 1 and destabilise Windows), make the
fullscreen Mac desktop present through a path DWM is not in:

* **True exclusive fullscreen / independent flip.** Keep the single-HWND flip-model
  swap chain in `desktop_window.cpp`. For Mac Mode, drive it as a DXGI **independent
  flip** (borderless fullscreen that matches the output exactly, `DXGI_SCALING_NONE`,
  back-buffer = output size, `FLIP_DISCARD`, and `DXGI_SWAP_EFFECT_FLIP_DISCARD` with
  `DXGI_PRESENT_ALLOW_TEARING` when a VRR/compatible path is wanted), or request
  classic exclusive fullscreen via `SetFullscreenState(TRUE, ...)`. On an independent
  flip, the DXGI runtime scans the swap chain straight out to the display plane and DWM
  does **not** composite it — the overhead the owner is chasing is gone, with DWM still
  alive for everything else.
* This is a rendering change, not a system hack: it needs output-mode matching, handling
  mode changes and `WM_SIZE`, Alt-Tab / focus-loss (drop the exclusive mode, keep the
  frame), and HDR/scaling decisions. It belongs in `desktop_window.cpp` behind a
  "Mac Mode present" flag, and it is testable on the Windows host the same way the rest
  of that file is.

If the goal is strictly "no DWM composition on the Mac output", this reaches it without
any of the risk below. **This is the recommended path.**

### Why WSM will not automate replacing `dwm.exe`

There is no supported Windows switch to disable DWM; `DwmEnableComposition(DWM_EC_DISABLECOMPOSITION)`
was removed after Windows 7. The community methods
([Ingan121/DWMSwitch](https://github.com/Ingan121/DWMSwitch),
[TK50P/NoMoreDWM](https://github.com/TK50P/NoMoreDWM)) work by replacing `dwm.exe` /
`dwminit.dll` with a stub so the composition engine never starts. Reading those READMEs
and their approach (read-only — nothing from them is copied into this repo):

* It takes down composition **for the whole OS**, not just the Mac display. WSM's own
  seamless path (DirectComposition) dies, and so does most modern Windows UI chrome.
* It fights Windows File/Resource Protection and resiliency, which restore `dwm.exe`;
  you end up maintaining a patched system file across updates.
* The failure mode is a machine that boots to no usable desktop — recoverable only from
  Safe Mode or a recovery environment. That violates policy condition 2 (never leave the
  PC unbootable without a *tested* recovery path).

Because the exclusive-fullscreen presenter reaches the actual goal without replacing a
protected OS binary, WSM does **not** ship `Enable-NoDwm.ps1` / `Disable-NoDwm.ps1` that
swap `dwm.exe`. If you want to experiment with the community tools yourself, do it in a
**disposable VM snapshot first**, keep a verified backup of every file touched, and have
a recovery USB ready. The checklist below is what such an experiment must satisfy before
it goes anywhere near the real PC — but the supported presenter is the better answer.

### If you still experiment with DWM removal (owner-run, not WSM)

* Do it in a VM with a **snapshot taken first**; prove restore works before touching bare
  metal.
* Back up `C:\Windows\System32\dwm.exe` and `dwminit.dll` (and any other file the tool
  changes) and **verify the backup hashes** before replacing anything.
* Write down the Safe-Mode recovery steps and test getting into Safe Mode on the target
  PC *before* the change (`Shift`-restart → Troubleshoot → Startup Settings).
* Test to verify: does the machine still boot to a login and a usable session? Does the
  WSM fullscreen Mac desktop present (path 2)? Does anything that relied on
  DirectComposition — including WSM's seamless windows (path 1) — still work, or is it
  now expected to be off? Measure whether composition-off actually lowered frame latency
  versus the independent-flip presenter; if it doesn't beat it, it isn't worth the risk.

---

## Sources

* Microsoft Defender exclusions / `Set-MpPreference`, `Add-MpPreference`,
  `Get-MpComputerStatus` — Microsoft Learn (Defender Antivirus PowerShell reference;
  "Configure and validate exclusions" for virtualization).
* Tamper Protection is a UI/managed toggle, not scriptable by design — Microsoft Learn,
  "Protect security settings with tamper protection".
* DirectComposition is part of the DWM composition stack; `WS_EX_NOREDIRECTIONBITMAP`
  windows are composited by DWM — Microsoft Learn, DirectComposition overview.
* DXGI flip model and independent flip / `DXGI_SWAP_EFFECT_FLIP_DISCARD`,
  `DXGI_PRESENT_ALLOW_TEARING`, `SetFullscreenState` — Microsoft Learn, "For best
  performance, use DXGI flip model".
* Community DWM-removal approaches (read-only references for *why* the approach is risky,
  not used in this repo): <https://github.com/Ingan121/DWMSwitch>,
  <https://github.com/TK50P/NoMoreDWM>.

## Status

* Defender: `Set-MacModeDefender.ps1` written; reviewed on Linux (no `pwsh` here to parse
  it). **Not yet run on the PC.** The scoped-task behaviour, and whether Windows
  re-enables protection under it, must be verified on the real machine.
* DWM: findings and design only. The exclusive-fullscreen presenter is **not yet
  implemented** in `desktop_window.cpp`; `dwm.exe` replacement is intentionally not
  shipped.

---

## C. The Mac account: sign in to macOS, nothing else

*(Section C is maintained with `scripts/Install-MacMode.ps1`, `src/wsm-runtime/src/wsm_mac_mode.cpp` and
`src/wsm-runtime/include/wsm/mac_mode.hpp`. Sections A and B above are maintained with
`scripts/Set-MacModeDefender.ps1` and `desktop_window.cpp`.)*

**What it is.** A dedicated local Windows account, "Mac" by default. Sign out of Windows completely, pick **Mac** at
the sign-in screen, and that session runs only what QEMU and the Mac need:

* **No** Explorer, taskbar, Start, desktop icons, OneDrive, startup apps (Run keys, the Startup folder), tray apps,
  WSM Manager or tray. Explorer is the program that starts all of those, and it never starts in this account.
* Instead the account's shell is `wsm-macmode.exe`. It starts wsmd, starts macOS, and shows the Mac full screen through
  the desktop window ([desktop-mode.md](desktop-mode.md)). It asks for the exclusive-fullscreen / independent-flip
  presenter (section B: `"exclusive":true,"mac_mode":true` in `POST /api/desktop`, the same as
  `wsm desktop --exclusive`). A wsmd without that presenter ignores the two keys and opens the ordinary borderless
  window. Then it stays behind the Mac as the session's only window.
* **Optional services stop** while the account is signed in, and **every one comes back** when it signs out.
* **The VM may get more RAM** in Mac Mode (`-RamGiB`). Your normal size comes back at the next start outside Mac Mode.
* Your own account is not changed: not its settings, not its startup apps, not its registry.

### What it cannot remove (honestly)

| Thing | Why it stays | What Mac Mode does instead |
|---|---|---|
| **Microsoft Defender** | Tamper Protection is a gate only a person may open; Mac Mode never stops, disables or scripts around Defender, and its service list protects every Defender service whatever you add | `-DefenderExclusions` runs `Set-MacModeDefender.ps1 -Action Apply` (section A): VM folder and QEMU/wsmd exclusions, with that script's own consent and undo. Anything more is section A's opt-in, not this installer's |
| **DWM** (`dwm.exe`) | Part of Windows; without it nothing draws | The exclusive / independent-flip presenter keeps DWM out of the Mac's frames (section B) |
| **The sign-in machinery** (winlogon, LogonUI, `csrss`, `lsass`, `fontdrvhost`, `sihost`, `ctfmon`) | Needed for any session | Nothing; they are small |
| **Machine-wide scheduled tasks** | They belong to Windows and to other software | Not touched. They are why the list is about services, not tasks |
| **Services that Windows or the network need** | Boot, RPC, DHCP/DNS, firewall/BFE, networking, Windows Update, the hypervisor services, audio, the NVIDIA **display driver** service, UsbDk, the Task Scheduler, WSM's own | On the protected list in `mac_mode.hpp`, which always wins over `-StopServices`. Drivers and boot/system-start services are never touched |
| **Ctrl+Alt+Del** | A Windows security feature | Still works: Lock, Sign out, Task Manager. Its **Restart** and **Shut down** shut macOS down cleanly first and then **sign out** (Windows lets a shell delay but not reshape a restart); use the Mac Mode menu to restart or turn off the PC |

**Why not Shell Launcher?** Windows' supported kiosk shell replacement (Shell Launcher v2) exists only in Enterprise,
Education and IoT Enterprise. This PC runs Windows 11 Pro, so Mac Mode uses the older per-user shell value instead:
`HKCU\Software\Microsoft\Windows NT\CurrentVersion\Winlogon\Shell` in the **Mac account's own** registry. Userinit reads
it at that account's sign-in and runs it instead of Explorer. Every other account keeps Explorer. The installer writes it by
loading the account's `NTUSER.DAT` (the profile is created first with `CreateProfile`, so nobody has to sign in).
RunOnce or Active Setup would not work for this: Explorer processes both, and Explorer never runs here.

### Install

In an **elevated** Windows PowerShell (right-click > Run as administrator). The script never elevates itself:

```powershell
cd <WSM folder>\scripts
.\Install-MacMode.ps1 -DryRun -RamGiB 24      # the plan and the services it would stop; changes nothing
.\Install-MacMode.ps1 -RamGiB 24              # prints the same plan, asks, then installs
```

It prints the plan first and asks before it changes anything (`-Force` skips the question). Then it:

1. creates `%ProgramData%\WSM\MacMode` (SYSTEM and Administrators: full; Users: read) with `config.json` and
   `install.json`, the record of everything it did;
2. copies `wsm-macmode.exe` to `%ProgramFiles%\WSM\MacMode`. Only administrators can change it there, and the SYSTEM
   tasks run only this copy;
3. creates the **standard** account (Users group only) with a random 24-character password. The password is saved
   DPAPI-encrypted for your Windows account only, in `%LOCALAPPDATA%\WSM\mac-mode-password.dpapi`. See it with
   `.\Install-MacMode.ps1 -ShowPassword`. Alternatives: `-Password (Read-Host -AsSecureString)`, or `-NoPassword`, which
   you must ask for explicitly (anyone at the PC can then sign in to it);
4. creates its profile and sets its shell (last, so the account becomes Mac Mode only when everything else is ready);
5. lets the account change files in the WSM folder and the storage folders its junctions point to (Manager > Storage,
   e.g. `D:\WSM\vms`). It does **not** let the account change programs or scripts there. Folders holding
   `.exe/.dll/.ps1/.py/...` and `.git` get deny entries: no writing, no deleting, no renaming of the folders above
   them, no new files next to a program. Otherwise the Mac account could plant something that your own account runs
   later. All entries are for the Mac account only, are listed in `install.json`, and are removed by `-Uninstall`;
6. registers two scheduled tasks that run as **SYSTEM** (a standard account cannot stop services):
   * `\WSM\Mac Mode - trim services`: at the Mac account's sign-in.
   * `\WSM\Mac Mode - restore services`: at every boot and every sign-out (Winlogon event 7002).

   The Mac account may run them (the shell runs "restore" before it signs out). It may not change them.

| Option | Meaning |
|---|---|
| `-AccountName Mac` | The account name. An account that exists and was not created by this installer is never touched: the installer stops |
| `-RamGiB N` / `-Cpus N` | VM size in Mac Mode (see below) |
| `-StopServices a,b` / `-KeepServices c` / `-NoDefaultServices` | Edit the service list (names or patterns like `Xbl*`) |
| `-ServiceMode disable` (default) / `stop` | `disable`: Disabled for the session, then stopped, so a trigger cannot restart it; the saved start type comes back. `stop`: stop only |
| `-AutoLogin` | Sign in to Mac automatically at boot (below) |
| `-Scale fit\|fill\|integer\|native`, `-Presenter exclusive\|borderless`, `-ShutdownTimeoutS 180` | The display and how long macOS gets to shut down |
| `-DefenderExclusions` | Runs `Set-MacModeDefender.ps1 -Action Apply` (section A) |
| `-WsmRoot`, `-BinDir` | Where WSM is (default: your Manager storage choice, else `%LOCALAPPDATA%\Programs\WSM`; programs in `<root>\bin`) |
| `-Repair` | Install again over an existing Mac Mode (new exe, config, tasks, permissions) |
| `-Uninstall [-KeepAccount]` | Undo everything (below) |

The WSM folder may stay inside your own profile (`C:\Users\you\AppData\Local\Programs\WSM`). The Mac account reaches it by
its full path through Windows' "bypass traverse checking" right, without being able to list your profile. A folder
outside any profile (`D:\WSM`) is tidier.

### Services

Default list (all optional on a PC that only runs the Mac): `SysMain`, `WSearch`, `Spooler`, `PrintNotify`,
`DiagTrack`, `dmwappushservice`, `diagsvc`, `DPS`, `WdiServiceHost`, `WdiSystemHost`, `WerSvc`, `PcaSvc`, `MapsBroker`,
`RetailDemo`, `Fax`, `wisvc`, `lfsvc`, `TabletInputService`, the Xbox services (`XblAuthManager`, `XblGameSave`,
`XboxGipSvc`, `XboxNetApiSvc`, `GamingServices`, `GamingServicesNet`), the NVIDIA **container and telemetry** services
(`NvContainerLocalSystem`, `NvContainerNetworkService`, `NvTelemetryContainer`, `FvSvc`; the display driver and
`NVDisplay.ContainerLocalSystem` stay), and the Edge updaters (`edgeupdate`, `edgeupdatem`,
`MicrosoftEdgeElevationService`). Per-user service templates (`OneSyncSvc_*`...) are not in it: changing one changes it
for every user.

How it stays reversible:

* Before it changes anything, trim writes `services-state.json`, atomically, with each service's start type,
  delayed-start flag and whether it was running.
* A second trim (sign in twice without a restore in between) keeps the first originals.
* Restore puts back exactly those values. It starts the services that were running and deletes the file only when
  every service is back. Otherwise the next boot or sign-out tries again.
* An unreadable state file stops both trim and restore (nothing is overwritten), and the log says so.
* One trim or restore runs at a time (`Global\WSM.MacMode.Services`).
* Restore waits until the Mac account has no session. On another account's sign-out it leaves things alone while Mac
  is still signed in.

Log: `%ProgramData%\WSM\MacMode\services.log`. Now: `"%ProgramFiles%\WSM\MacMode\wsm-macmode.exe" services status --out
status.txt`.

### RAM in Mac Mode

`-RamGiB 24` writes `memory_mib` to `config.json`. The shell starts wsmd with `WSM_MAC_MODE=1`, and wsmd then sizes the
VM before its cold start:

* **Without resource profiles:** wsmd saves the normal size in `runtime\config\mac-mode-restore.json`, sets the Mac
  Mode size, and puts the saved size back at the first cold start outside Mac Mode. Then it deletes the file.
* **With resource profiles** ([resource-profiles.md](resource-profiles.md)): Mac Mode uses the *desktop* profile, with
  `memory_mib` / `cpus` on top when they are set. Nothing is saved, because the profiles already choose the size at each
  start.
* **The limit:** all but 4 GiB of the PC's RAM, never less than the normal limit (half). CPUs: at most all but one.
  With Windows reduced to QEMU, those 4 GiB are enough for Windows itself.
* **Adaptive memory** ([adaptive-memory.md](adaptive-memory.md)) works as before. `memory_mib` is the allowance it
  grows into.

Log lines in `logs\runtime.log`: `Mac Mode size: ...` and `normal size back after Mac Mode: ...`.

### Using it

* **Ctrl+Alt+Shift+M**: the Mac Mode menu (Back to the Mac, Start macOS again, Shut down the Mac and sign out,
  ... and restart Windows, ... and turn off the PC). It also appears by itself when macOS shuts down (Apple menu >
  Shut Down).
* **Ctrl+Alt+Shift+Q**: shut the Mac down cleanly and sign out, back to the sign-in screen. This is the emergency
  exit: it never kills the VM on its own. If macOS does not stop within `shutdown_timeout_s`, it asks you whether to
  keep waiting or sign out anyway.
* Signing out any other way (Ctrl+Alt+Del > Sign out, Windows Update restart, power button set to "shut down"): the
  shell holds the sign-out (`ShutdownBlockReasonCreate`), shuts macOS down, then signs out.
* The Mac's own key handling is unchanged ([desktop-mode.md](desktop-mode.md)): Ctrl+Alt+M and Ctrl+Alt+Enter still
  work, and the Windows key goes to the Mac while it has focus.
* If wsmd stops, the shell starts it again (three times, then it shows the menu). WSM still running in another
  signed-in account (port 17421 owned by another session) is reported instead of fought over: sign that account out,
  not just "Switch user".
* The shell's log is `%LOCALAPPDATA%\WSM\mac-mode.log` in the Mac account's profile.
* The Mac account has its own wsmd API token (`%LOCALAPPDATA%\WSM\api-token` in its profile). The shell sends it as
  `Authorization: Bearer` and reads it again after a 401.

### Automatic sign-in (`-AutoLogin`)

Opt-in. This is the only change outside the Mac account's hive and WSM's own keys:

* `HKLM\...\Winlogon` gets `AutoAdminLogon=1`, `DefaultUserName=Mac` and `DefaultDomainName=<PC>`. Their previous
  values are saved in `install.json`.
* The password goes to the **LSA secret** `DefaultPassword` (as Sysinternals Autologon does), never into the registry as
  text.
* The installer refuses if automatic sign-in is already set up for anyone, or if an old password is stored for it. Turn
  that off first, so `-Uninstall` can put things back exactly.
* `-Uninstall` restores the three values and deletes the secret.
* Hold **Shift** while Windows signs in to get the sign-in screen instead.

Anyone who can turn the PC on then reaches the Mac account. Its rights are a standard user's, but it can change the VM's
files. Use it only on a PC that you alone use.

### Uninstall

```powershell
.\Install-MacMode.ps1 -Uninstall            # or -Uninstall -KeepAccount
```

Sign the Mac account out first. The uninstaller then:

1. puts the services back (it stops if one fails, unless `-Force`);
2. removes the tasks, the permission entries and automatic sign-in;
3. offers to run `Set-MacModeDefender.ps1 -Action Uninstall` if `-DefenderExclusions` was used;
4. deletes `%ProgramFiles%\WSM\MacMode` and `%ProgramData%\WSM\MacMode`;
5. deletes the account and its profile, but only if this installer created them. With `-KeepAccount`, the account
   stays and its shell goes back to Explorer.

The VM's normal size comes back at its next start from your account.

### Recovery

From your normal (administrator) account:

* **Services still stopped** (a crash, a power cut): the boot task restores them at the next boot. To restore them now:
  `& "$env:ProgramFiles\WSM\MacMode\wsm-macmode.exe" services restore --out r.txt; Get-Content r.txt`. If it reports an
  unreadable state file, look at `%ProgramData%\WSM\MacMode\services-state.json`. It holds each service's original
  start type (2 automatic, 3 manual, 4 disabled). Set them by hand in `services.msc`, then delete the file.
* **The Mac account shows a black screen, or "Mac Mode is not set up"**: sign out with Ctrl+Alt+Del > Sign out, then
  from your account run `.\Install-MacMode.ps1 -Repair`, or `-Uninstall`.
* **Automatic sign-in loops into a broken Mac account**: hold Shift during sign-in, or pick your account at the
  sign-in screen after signing Mac out. Then run `-Uninstall`.
* **Nothing works**: the account can be deleted like any other (Settings > Accounts > Other users). The services come
  back at the next boot as long as `%ProgramData%\WSM\MacMode` and the restore task exist.
* **`install.json` is unreadable**: the installer stops rather than guess. Fix or restore the file, or undo the listed
  steps by hand. The permission entries are all for the Mac account's SID, so `icacls <folder> /remove <SID>` on the
  WSM folder and storage folders removes them.

### Troubleshooting

| Symptom | Check |
|---|---|
| Explorer appears in the Mac account | The shell value is missing: `-Repair`. If the profile could not be created without a sign-in, sign in to Mac once, sign out, then `-Repair` |
| "wsmd.exe was not found" | `bin_dir` in `config.json` is wrong (WSM moved): `-Repair -BinDir <folder>` |
| macOS does not start, access denied in `logs\runtime.log` | The Mac account lacks rights on a folder WSM uses (a storage folder made after install): `-Repair` |
| QEMU cannot create the VM (WHPX access denied) | Rare for a standard user. Check that your own account runs WSM without "Run as administrator". If it needs that, Mac Mode cannot run either |
| A service keeps running in Mac Mode | Mode `stop` lets triggers restart it: use `disable`, or check `services.log` (protected services are skipped and listed by `services plan`) |
| The Mac menu does not open | Another program took Ctrl+Alt+Shift+M: change `menu_hotkey` in `config.json` |
| Task Manager > Run new task | Works, like in any session; Mac Mode is a dedicated setup, not a lock-down |
| Updates to WSM | Run them from your own account: the Mac account cannot change WSM's programs (by design) |

### Security model in short

* The Mac account is a standard user and is never added to Administrators.
* It can change the VM and WSM's data, so give its password only to people you would trust with your VM.
* It cannot change WSM's programs or scripts, the Mac Mode program the SYSTEM tasks run, `config.json`, or the tasks.
* The SYSTEM side reads only the admin-only `config.json` and a fixed command line. `services plan --config` reads
  another file but changes nothing.
* Protected services win over every list. Defender is never touched by this part.

### Tests

* `tests/wsm_mac_mode_tests.cpp` (Linux and CMake): service patterns and the protected list, the trim plan, the
  saved-state JSON round trip and merge, the restore plan, the config parser, the VM size decisions.
* `tests/mac-mode/Test-MacMode.ps1` (Windows PowerShell, no Pester, no admin, changes nothing):
  * the pure installer functions: names, lists, RAM, `config.json`, task XML/SDDL, the permission plan, the manifest
    round trip, the plan;
  * with `-MacModeExe`, the real `services plan`;
  * PSScriptAnalyzer, when it is installed.
* Not run yet: everything on Windows. The PowerShell has not been parsed by PowerShell (no `pwsh` in the build
  container) and `wsm-macmode.exe` was only built with MinGW. First run on the PC:
  1. `Test-MacMode.ps1`
  2. `-DryRun`
  3. install
  4. sign in to Mac, then `services status`
  5. sign out, then `services status`: nothing saved, all back
  6. `-Uninstall`
