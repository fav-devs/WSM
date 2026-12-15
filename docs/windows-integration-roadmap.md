# Windows integration roadmap

Written after reading the code on branch `feature/per-window-capture` (base: WSM 0.2.6 plus the per-window
capture work). "Exists" means found in the source, not verified live. Size: S = days, M = 1-3 weeks, L = more.
Risk is about macOS/TCC/Apple behaviour changes and about the VM's CPU budget.

The Manager (settings, setup, app library) is the native WinUI 3 app in `src/wsm-manager-winui`, started by
`WsmManager.exe`; the WebView2/HTML Manager is gone ([ui-winui.md](ui-winui.md)). Items below that mention Manager
UI refer to it.

Mechanisms available today that most items build on:
- **SSH into the guest** (`WindowStreamer::guest_exec`, the persistent shell `quick()`): run any command as `wsm`.
- **QMP/VNC** (`input-send-event`, screendump): synthetic keyboard/mouse, also used by the Setup Assistant automation.
- **`wsm_winshot serve`** (guest LaunchAgent in the Aqua session, TCP 4445 through an ssh -L): a long-lived process
  with the user's GUI session, the Screen Recording grant and (optionally) Accessibility. The right host for
  anything that needs a GUI session (notifications, pasteboard images, Dock badges, CGEvents).
- **JXA window reporter** (`kWindowScript` in `window_streamer.cpp`): already polls windows, the pasteboard text
  and runs inside the Aqua session over ssh (no TCC needed for what it does).

## Status table

| # | Item | Today | Windows side | Guest side | Size | Risk |
|---|------|-------|--------------|-----------|------|------|
| 1 | Mac notifications -> Windows toasts | **Guest side done, untested on macOS** (branch `feature/guest-automation`): `wsm_notify` LaunchAgent reads usernoted's DB (needs Full Disk Access), de-duplicates by `rec_id`, rate-limits, privacy switch `content=full|title|none`; on/off file `~/Library/Application Support/WSM/notifications`, honoured by `wsm-trim.sh` (keeps `notificationcenterui` when on). Lines `N <b64 json>` leave through `wsm-guest-agent pump`, which the host's window reporter runs and whose lines it passes on; `NOTIFY_ACK <id>` comes back through `~/Library/Caches/WSM/host-commands` ([guest-host-protocol.md](guest-host-protocol.md), [guest-notifications.md](guest-notifications.md)) | Done on `feature/all` (`notify_service.cpp`, `send_guest_command`): WinRT toast per `N` line, de-duplication, `NOTIFY_ACK`; the reporter hook that runs `pump` is on this branch | Done: `src/wsm-guest-agent/notify/`, `install-notify.sh`; FDA through #19 | L -> S (host) | High: private DB format per macOS release (parser tolerant, fixtures in `tests/fixtures/notifications`) |
| 1b | Click-through from toast to the app | **Missing** (but `launch_app()` and `focus_guest_window()` exist) | Toast activation -> wsmd named pipe/CLI `wsm.exe open` | `open -b <bundle>` already used by `launch_app` | S once #1 exists | Low |
| 2 | Taskbar: per-window icon, grouping | **Exists** (`set_window_identity`: AUMID, icon, RelaunchCommand/IconResource/DisplayName, pinning relaunches via `wsmlaunch.exe`) | - | - | - | - |
| 2b | Jump lists, progress, badge counts | **Missing** (no `ICustomDestinationList`, `ITaskbarList3::SetProgressValue`, `SetOverlayIcon`) | `ICustomDestinationList` per AUMID (recent files, "New window" tasks that call `wsmlaunch.exe`); `ITaskbarList3` progress/overlay | Dock badge: poll `lsappinfo info -only StatusLabel <asn>` (or `lsappinfo list`) over ssh once a second for running apps; progress has no generic macOS source (Finder copies, Safari downloads only) | M (badges), S (jump list tasks) | Medium: `lsappinfo` output format is undocumented |
| 3 | System tray menu | **Partially.** `tray_icon.hpp`: Open WSM / Stop macOS / Quit WSM completely | Extend `TrayIcon`: VM state line, Pause/Resume (the `runtime.pause/resume` calls exist and are used by idle logic and a wsmd command), per-app list from the streamer's window table (`wins_`, same data as `debug_json`), "Free memory when idle" toggle (`idle-shutdown` file) | none | S | Low |
| 4 | Start menu shortcuts | **Exists** for installed Mac apps (`create_app_start_menu_shortcut`: Start menu + Desktop, own icon via `convert_icns_to_ico`, AUMID, `wsmlaunch.exe`), removal on uninstall | - | `wsm-system-icons.sh`, `fetch_system_icons()` for icons | - | - |
| 4b | File-type associations | **Partially.** `register_windows_shell_associations` registers only `.dmg`, `.pkg`, `.app` to `wsm.exe open "%1"` (HKCU). Dropping files on a window opens them (`open_dropped_files`: `~/Windows/<drive>/...` when shared, else copied to `~/Downloads`) | Per-app "Open with": HKCU `Applications\<exe>\shell\open\command` + `OpenWithProgids` for the UTIs each app declares; read `CFBundleDocumentTypes` from the app's `Info.plist` (guest `plutil -convert json`) at install time | `plutil`, `mdls` | M | Medium: Windows 11 protects default-app choice (UserChoice hash); can offer "Open with" but not silently become default |
| 5 | Clipboard: text | **Exists** both ways (guest: JXA polls pasteboard hash a few times a second -> `C <b64>` lines; host: `AddClipboardFormatListener` in `services.cpp` -> `set_guest_clipboard` -> `pbcopy`) | - | - | - | - |
| 5b | Clipboard: images, files, rich text | **Missing** (only `CF_UNICODETEXT`; no `CF_DIB/PNG/HDROP/HTML`) | Listener already there: add `CF_DIBV5`/"PNG", `CF_HDROP`, `HTML Format`, RTF | Images: `pbpaste -Prefer png` / `osascript -e 'the clipboard as «class PNGf»'` and the reverse through a temp file; files: copy through the WebDAV share (`~/Windows`) and put file URLs on the pasteboard; rich text: `pbpaste -Prefer rtf/html`. All of it is best done in `wsm_winshot serve` (has `NSPasteboard` and no ssh round-trip) | M | Low-Medium: large images over the tunnel |
| 6 | Drag and drop Windows -> Mac | **Partially.** `DragAcceptFiles` + `WM_DROPFILES` -> `open_dropped_files` opens files in the target app (not a true drop at the pointer position) | Keep; true drop would need `IDropTarget` and QMP drag simulation | A real drop = synthesize mouse down/up with a file promise; hard | M | Medium |
| 6b | Drag and drop Mac -> Windows | **Missing** | `IDropSource` + `DoDragDrop` with `CF_HDROP` of a materialised temp file | Detect a drag from the Mac window (mouse down + move + drag pasteboard `NSPasteboardNameDrag` changes in `wsm_winshot`), export to the share | L | High |
| 7 | Path mapping | **Exists, slow:** `WebDavServer` on the host, mounted at `~/Windows/<drive>` (`mount_share`, `set_share`) | Replace/augment: SMB (needs Windows file sharing enabled, admin) or a virtio-9p/virtiofs share exposed by QEMU (`-fsdev` + `-device virtio-9p-pci`; **macOS has no virtio-9p/virtiofs client**, so not usable) -> SMB or NFS is the practical alternative | `mount_smbfs` (the guest reaches the host at the slirp gateway 10.0.2.2) | M | Medium: credentials, firewall, QEMU user-net throughput |
| 8 | Audio out | **Partially.** `-audiodev dsound` + `virtio-sound-pci` (`streams=1`, one stream) | Check macOS side has a driver for virtio-sound (WSM ships the QEMU build); verify latency | - | S (verify) | Medium: depends on the guest driver |
| 8b | Microphone | **Unknown/likely missing.** One stream configured; no input device wiring, no TCC grant | `-audiodev dsound,id=snd0,in.*` + a second `streams=2`; Windows microphone consent | Microphone TCC grant for each app that records (not scriptable under SIP; per-app prompts) | M | High (TCC prompts per app) |
| 9 | Camera | **Missing** | QEMU `usb-host` passthrough of a webcam, or a virtual camera device | macOS UVC driver handles passthrough | L | High: USB passthrough on Windows needs WinUSB/libusb driver replacement |
| 10 | Global hotkeys | **Missing** (`RegisterHotKey` / low-level hooks absent) | `RegisterHotKey` for show/hide, Spotlight-like launcher | - | S | Low |
| 11 | Alt-Tab / Snap / taskbar thumbnails with real content | **Unverified.** Windows use `WS_EX_NOREDIRECTIONBITMAP` + DirectComposition swap chains; DWM may show blank thumbnails for them. No `DwmSetIconicThumbnail`/`DwmSetIconicLivePreviewBitmap` | Provide iconic thumbnails from the last presented frame (`frames_by_win_` already keeps it) via `DWMWA_FORCE_ICONIC_REPRESENTATION` + `DwmSetIconicThumbnail`; Snap itself works as normal window resize and is forwarded (`place_req_`, `on_window_action`) | - | M | Medium |
| 12 | Fractional DPI / multi-monitor | **Partially.** Per-monitor v2 awareness in the compositor and Manager, `ui_scale()` used for placement; frames are 1 guest px per point (scale 1.0) so Windows scales bitmaps | Render at the monitor scale: ask the guest for a larger framebuffer scale (reims resolution) or accept bilinear scaling; handle `WM_DPICHANGED` (not handled) and monitor moves | Guest resolution is fixed at VM start (`reims-graphics-pci,resolution=`) | M-L | Medium |
| 13 | Rounded corners / Mica / frame matching | **Partially.** `DWMWA_WINDOW_CORNER_PREFERENCE` + no border; app-side rounding in `round_window_pixels`; menu/popup windows guest-drawn | Mica/Acrylic needs `DWMWA_SYSTEMBACKDROP_TYPE` and transparent client; not feasible for opaque Mac content except for chrome-less areas | - | S (verify), L (real Mica) | Low |
| 14 | IME / Unicode input | **New (this branch).** `VK_PACKET`/`WM_CHAR`/`WM_IME_CHAR` -> `on_text`; US characters as key events, the rest through `wsm_winshot` `TYPE` (needs Accessibility). Non-US layouts typing through physical keys still send US key codes (e.g. German `z` key = `y` on a US map): fix by routing all printable `WM_CHAR` through the text path when the layout is not US | - | Accessibility grant | S-M | Medium |
| 15 | Default browser / URL handoff both ways | **Guest side done, untested on macOS**: "WSM Link Router.app" (http/https/mailto/tel + HTML) routes clicked links by `link-rules.json` to Windows (`U <b64 url>`) or a Mac app; `OPENURL <b64 url>` opens a Windows link in the Mac (scheme allow-list, GUI session); loop guard both ways; previous default apps saved and restored ([link-router.md](link-router.md)) | Done on `feature/all` (`link_rules.hpp`): opens `U` URLs (http/https/mailto/tel, at most 2048 characters) with a mirror loop guard, sends `OPENURL` through `host-commands`. Guest rules use the same `match`/`target` host matching | Done: `src/wsm-guest-agent/link_router/`; default set with `LSSetDefaultHandlerForURLScheme` (macOS asks once for http/https) or, unattended, `install-link-router.sh --plist` + logout | M -> S (host) | Medium: browser confirmation dialog; LaunchServices plist format |
| 16 | Auto start / pause / resume when idle | **Exists.** `wsmd.cpp`: macOS pre-warmed at login, paused (vCPUs stopped via QMP `stop`) after a few minutes with no window, resumed on app open; optional "idle-shutdown" after 7 minutes paused; `no-autopause` file; resume on `wsmlaunch.exe`. Setup Assistant automation also exists | Surface the toggles in the tray and Manager | - | S | Low |
| 17 | Resource caps | **Partially.** CPU/RAM chosen at provisioning (`compute_recommended_guest_resources`, `ram_mb`) and fixed at VM start | Live caps: Windows job-object CPU rate limit / priority class on `qemu-system-x86_64.exe` (`JobObjectCpuRateControlInformation`), working-set limit; QMP `balloon` not available for macOS | - | S (CPU cap), M (memory) | Low |
| 18 | Idle guest CPU (found live: QEMU ~270% with a few windows) | Measured, see `per-window-capture.md` | Cap CPU with the job object (#17) as a stopgap | Reduce `WindowServer`/`replayd` load: persistent `SCStream` (`--sckstream`) instead of polling screenshots; trim Spotlight/`mds`/`installd` | M | Medium |
| 19 | Unattended Screen Recording + Accessibility grants | **Guest side done, untested on macOS**: `grants/wsm-grants.sh` inserts TCC rows (ScreenCapture, Accessibility, PostEvent, SystemPolicyAllFiles) for the helpers signed with the stable "WSM Dev Signing" identity, during **one** boot with SIP relaxed through OpenCore `csr-active-config` (`grants/wsm-sip.sh`, restored right after); `--verify`, `--revoke`, backups. UI-driven route below stays as the fallback ([unattended-grants.md](unattended-grants.md)) | Run the persisted state machine relax -> reboot -> grant -> restore -> reboot -> verify, always restore SIP (also after a crash); offline fallback `scripts/wsm-oc-csr.py` | Done: `src/wsm-guest-agent/grants/` | M -> S (host) | Medium: two reboots; whether 0x2 alone is enough on macOS 26 is unverified (default 0x67) |

## Unattended TCC grants (proposal)

> Superseded as the primary route by [unattended-grants.md](unattended-grants.md) (TCC.db rows during one boot with SIP
> relaxed through WSM's own OpenCore config). The UI route below remains the fallback when that fails.

TCC cannot be edited directly (SIP is on in the shipped guest), so the grants must be made through the UI, exactly as
the live test did. WSM already drives the macOS UI during setup. Proposed, in the provisioning step after the user
account exists and the LaunchAgent is installed:

1. Install `wsm_winshot` (signed with the stable self-signed identity, see `per-window-capture.md`) and the
   LaunchAgent; the helper starts in the Aqua session.
2. Trigger the prompts from the helper itself: `wsm_winshot check --request` (Screen Recording
   `CGRequestScreenCaptureAccess`, Accessibility `AXIsProcessTrustedWithOptions(prompt)`).
3. Detect the dialog (its window shows up in the window list as `universalAccessAuthWarn` / `UserNotificationCenter`)
   and drive it with QMP: `open "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"`
   (and `Privacy_Accessibility`) over ssh, then keyboard navigation (Tab/Space to the helper's switch, Return, then
   the account password in the admin prompt, typed with the same key injection the Setup Assistant code uses).
4. Verify through the helper (`HELLO ... perm=granted ax=granted`), retry/back off, and fall back to a one-line hint
   in the Manager ("grant Screen Recording to WSM Window Helper in the Mac") if the UI did not match.
Everything layout-dependent should be image/accessibility-label based rather than pixel-coordinate based, and
be skipped (not failed) when the user has already granted. The macOS 26 "bypass the system private window picker"
prompt for the legacy CG API also has to be handled the same way, or avoided by using ScreenCaptureKit.

## Suggested order

1. Tray menu items + idle/pause toggles (#3, #16): small, visible, no guest risk.
2. Text input hardening and the layout-aware text path (#14).
3. `--sckstream` and CPU cap (#18, #17) to fix idle load, then make winshot the default capture path.
4. Clipboard images/files through the helper (#5b), URL handoff (#15).
5. Provisioning of grants and helper install (#19), so the above works on fresh installs.
6. Notifications (#1) and Dock badges (#2b): highest value, highest macOS-version risk; prototype first.
7. Per-app "Open with" (#4b), thumbnails (#11), DPI (#12), file system performance (#7).
