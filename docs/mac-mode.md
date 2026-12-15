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

**Tool:** `scripts/Set-MacModeDefender.ps1` (held back from the merge into main pending the owner's
decision; the steps below need it).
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

### Implemented: the independent-flip present path

This recommended path is now in `desktop_window.cpp`, behind a flag, so the Mac Mode
launcher (built separately) can turn it on without any DWM change:

* **How it works.** With the flag set, and only for a single borderless-fullscreen
  output (not a normal window, not a multi-monitor span), the flip-discard swap chain
  is created with `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` when the adapter reports
  `DXGI_FEATURE_PRESENT_ALLOW_TEARING` (`IDXGIFactory5::CheckFeatureSupport`). The back
  buffer is the monitor's native size (the borderless window covers `rcMonitor`),
  `DXGI_SCALING_NONE`, and `Present(0, DXGI_PRESENT_ALLOW_TEARING)` — sync interval 0.
  `ResizeBuffers` keeps the tearing flag. If creation with the flag fails (a driver that
  misreports), it falls back to the ordinary flip path, so Mac Mode never fails to open.
  No `SetFullscreenState` (legacy exclusive) is used: borderless independent flip is
  robust across Alt-Tab and multi-monitor, and still gets DWM to hand the plane straight
  to the display.
* **The API the launcher calls** (pure present concern; the launcher owns the account,
  services and RAM profile, which live elsewhere):
  * HTTP: `POST /api/desktop` with `{"exclusive":true}` (plus the usual desktop fields).
  * CLI: `wsm desktop --exclusive` (alias `--mac-mode`), which also sets
    `match_resolution` so the guest display follows the monitor's resolution (the guest
    `DISPLAY` helper; see `desktop_prepare_guest`). If a dedicated
    `/api/vm/guest-display` endpoint lands, the launcher can drive the guest resolution
    through that instead — the present path does not depend on how the guest resolution
    is set.
  * In-process: `WindowStreamer::DesktopOptions::exclusive` →
    `DesktopWindow::Options::exclusive`. `exclusive` is honoured only when `borderless`
    and not `span`.
* **Leaving.** The existing desktop hotkeys apply: `Ctrl+Alt+Win` releases keyboard
  capture, hold `Esc` or `Ctrl+Alt+Enter` leaves fullscreen (which drops the tearing
  present), and `Ctrl+Alt+M` toggles the whole desktop. The launcher adds its own
  shut-down / sign-out hotkeys on top.
* **Stats, for the owner's PresentMon check.** `wsm desktop --status` (and
  `GET /api/desktop`) now report `exclusive`, `tearing` (the flag was accepted),
  `frame_stats` (`GetFrameStatistics` succeeds — a real flip/independent path is active)
  and a `present_mode` label such as `flip-discard, independent-flip candidate
  (tearing)`. The app cannot see DWM's final verdict; **confirm "Hardware: Independent
  Flip" with PresentMon / the DXGI frame stats on the PC**. The label says "candidate"
  precisely because only the OS-level trace confirms it.
* **Note on wsmd auth.** When wsmd starts requiring the bearer token in
  `%LOCALAPPDATA%\WSM\api-token` (see `docs/architecture.md`, "Talking to wsmd"), the
  present path is unaffected, but any client of `/api/desktop` — `wsm desktop` and the
  launcher included — must send `Authorization: Bearer <token>`. The launcher and wsmd
  run in the same Mac-Mode account, so they share that `%LOCALAPPDATA%`.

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
* DWM: the independent-flip present path is **implemented** in `desktop_window.cpp`
  behind the `exclusive` flag (`wsm desktop --exclusive`) and host-tested (pure present
  logic unit-tested; DXGI calls MinGW-checked). The owner confirms "Hardware:
  Independent Flip" on the PC with PresentMon. `dwm.exe` replacement is intentionally not
  shipped.
* The Mac Mode account, shell launcher, service trimming and RAM profile are built
  separately (not in this change); the launcher turns the presenter on through the
  `exclusive` API above.
* wsmd bearer token: when wsmd requires it, every `/api/desktop` client (including
  `wsm desktop`) must send `Authorization: Bearer <token>` from
  `%LOCALAPPDATA%\WSM\api-token`. The present path itself is unaffected.
