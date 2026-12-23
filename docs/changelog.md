# Changelog

## WSM 0.2.9 merged (Dec 2026)

Upstream's 0.2.9 ([release notes](RELEASE-0.2.9.md)), merged as a real merge like 0.2.8 before it. This fork stays 0.3.0.

- **Switch between macOS 26 and 27** without losing either: `wsm macos27 switch 26|27`, or Settings > macOS 27. Also for a
  runtime that was taken back to 26 by hand. The GPU's displays follow the system that runs (one on 27, four on 26).
- **26's apps in 27**, copied once by themselves (`wsm macos27 apps`, "Bring apps"), through `wsmg macos27 apps`.
- **`logs\wsm.log`**: one main log with what WSM runs on and what went wrong, `logs\system.txt`, the logs of the run before,
  and a small dump when `wsmd` itself crashes. All of it is in the diagnostic report.
- **Setup**: answers Recovery's language question, starts an installation again that returned to Recovery, repairs a
  broken `reims-ctl` registry entry, and says when Windows blocked a program or another program uses WSM's port.
- **Lost GPU**: counted once per run; macOS is shut down properly before WSM restarts it or changes the graphics.
- **Windows**: corners with macOS's curve, a title bar click no longer starts a drag inside the Mac, a full-width menu bar
  strip, menus that close with their app, macOS's own input methods, and punctuation keys on non-US keyboards.
- Kept from this fork instead of upstream's version: Desktop mode (not "Mac mode"), edge resizing and size sync, the
  traffic lights, and the WinUI Manager (not the web Manager and its translations).

## Since the fork (after 0.2.6)

This repository started from the upstream WSM 0.2.6 release ([mxhm11cr/WSM](https://github.com/mxhm11cr/WSM),
commit `92e4b99`). Everything below was added on top of it and merged into the `feature/all` integration
branch: about 276 commits so far. It is grouped by area, not listed commit by commit. `git log
origin/main..origin/feature/all` has the full history.

Most of this work is **not yet released** and much of it has not run on a real Windows PC with a Mac guest. The
[status table](../README.md#status) says what was tested where.

### Manager

- New native **WinUI 3 Manager** (`src/wsm-manager-winui`, .NET 9, Windows App SDK, Windows Community Toolkit
  settings cards) with a NavigationView shell, Mica, light and dark themes, a Ctrl+K command palette, and pages for
  Apps, General, Desktop, Files, Network, Snapshots, Performance, Notifications, Links, Devices, Developer and Configuration.
- The **WebView2/HTML Manager was removed**, and so was `wsmd`'s UI file serving. Every feature it had is mapped
  to the WinUI app in [webview-removal-parity.md](webview-removal-parity.md). WebView2 is no longer needed to build or run WSM.
- `scripts/smoke-winui.ps1` checks that the Manager starts and every page draws, against the real daemon or
  `tools/mock-wsmd`. `tests/manager-winui/check.sh` type-checks it off Windows.
- **Six pages instead of sixteen** (Dec 2026): the navigation pane has Apps, Mac, Resources, Files & Network,
  Devices & Notifications and Settings, no groups. Each former page is now a section of one of them (stacked with
  "jump to" links; Apps has tabs; Settings has a search box over all its settings). Old page names keep working
  (`--page`, the tray's Snapshots, title-bar search, Ctrl+K "Go to Network"), through `NavMap.cs`:
  Apps (Library) -> Apps > Apps; Developer -> Apps > Developer; Running -> Mac > Running; Desktop -> Mac > Desktop;
  Snapshots -> Mac > Snapshots; Performance -> Resources > Performance; Memory -> Resources > Memory; General's disk
  space card -> Resources > Disk space; Files -> Files & Network > Files; Network -> Files & Network > Network;
  Links -> Files & Network > Links; Devices -> Devices & Notifications > Devices; Notifications -> Devices &
  Notifications > Notifications; General (Settings) -> Settings > General; Mac settings (MacSettings) -> Settings >
  Mac; Configuration -> Settings > Configuration. `--page` also takes `Page/section` (`Mac/desktop`).
  The six pages are built in code, but each has a `.xaml` file: `Frame.Navigate` creates pages through the XAML type
  information, and without it every page but Setup crashed (0xC0000005). A page or section that fails to show is now
  named: in a notice on the page, in `logs\manager-ui.log`, and with `--screenshot` in `<png>.error.txt` and
  `<png>.progress.txt` (the step a native crash stopped at). `--page Page/section --isolate` makes one section alone,
  and `smoke-winui.ps1` uses it to name the section of a failing page.

### Windows and the whole Mac

- **Per-window capture** with the `wsm_winshot` helper (changed-row frames, adaptive polling), on by default.
- **Window resize sync**: Snap and Maximize resize the Mac window; placement goes through Accessibility in one step,
  snapped tiles are kept, and sheets and dialogs stay with their window ([window-resize.md](window-resize.md)).
- **Windows Snap for Mac app windows**: Win+arrows, dragging to a screen edge, Snap Layouts over the green button
  and FancyZones work (a zero-width `WS_THICKFRAME`). An app that keeps its shape (iOS Simulator) is shown 1:1 in the
  middle of the tile on black as soon as it has answered, instead of stuck at the left with the rest transparent
  ([window-mode-resize.md](window-mode-resize.md#4a-snap-with-an-app-that-keeps-its-shape-ios-simulator-letterbox-not-stuck-at-the-left)).
  To test, with TextEdit and with Simulator: Win+Left/Right/Up/Down, drag to the left, right and top edge, Snap
  Layouts over the green button, a FancyZones zone; then unsnap and check the old size comes back.
- Unicode text input, and macOS's own input methods (Pinyin, Kana, Hangul) in Mac windows; multi-resolution icons everywhere; optional sharper scaling for fractional DPI.
- **Desktop mode**: the whole macOS desktop in one window or full screen, with hotkey, tray entry, CLI and scale
  modes ([desktop-mode.md](desktop-mode.md)).
- **Full session**: a separate macOS account signed in full screen, started from the Start menu, with a DPAPI-protected
  password and a menu in the Mac to go back to Windows apps ([full-session.md](full-session.md)).

### Apps and configuration

- **`wsm.toml`**: one declarative file for the whole setup, with validate, diff, apply (journal and rollback), export,
  a JSON Schema, `wsm config` and a Configuration page ([wsmfile.md](wsmfile.md)).
- **App library**: a *Mac Apps* folder in the Start menu kept in sync with the installed apps, "Add to WSM" for
  `.dmg`/`.pkg`/`.app` in Explorer, inspection before install, and scheduled app updates from Homebrew, the App
  Store, Sparkle feeds or download URLs, with backup and rollback ([app-library.md](app-library.md)).

### Files and storage

- **Mac files in Explorer** (`wsmfs`): the Mac home folder as cloud-file placeholders over SFTP ([mac-files.md](mac-files.md)).
- **Native shared folder**: WSM's own macOS file-system kext (`WsmFsClient.kext`) and a shared-memory PCI device in QEMU
  (`wsm-fs-pci`) serve a Windows folder, or every fixed drive, to the Mac at near-local speed, without network
  sharing ([native-storage.md](native-storage.md)). The study also measured virtio-fs, NFS and sync designs.
- **Snapshots**: restore points, clones, switching the active Mac, and verified, resumable export/import of
  backups ([snapshots.md](snapshots.md)).

### Windows integration

- **Tray** with VM state, pause/resume, start/stop, files and snapshots; **global hotkeys** (show/hide all Mac
  windows, quick launcher, pause/resume) ([hotkeys.md](hotkeys.md)).
- **Host resource caps**: live CPU cap, priority and EcoQoS on QEMU ([host-resources.md](host-resources.md)).
- **Resource profiles**: lean for app windows, larger for the desktop ([resource-profiles.md](resource-profiles.md)).
- Taskbar and Alt+Tab thumbnails, drag and drop at the pointer position, dragging files out of Mac apps, clipboard
  images and rich text, Mac download progress and Dock badges on taskbar buttons, a jump list for windowless Mac apps.
- **Notifications** from the Mac as Windows toasts, and **link handoff** both ways with rules
  ([notifications.md](notifications.md), [link-router.md](link-router.md)).
- **Networking**: port forwards, and a LAN address for the Mac through `wsm-netbridge` and Npcap ([networking.md](networking.md)).

### Inside the Mac

- **`wsmg`**: one versioned, self-updating guest payload with rollback that replaces about twenty separately copied
  scripts ([guest-bundle.md](guest-bundle.md)).
- **Running Mac apps** mirrored in the tray, including windowless ones; **WSM Companion**, a menu-bar app that shows
  Windows from the Mac; one place for the Mac's WSM switches ([mac-apps-mirroring.md](mac-apps-mirroring.md),
  [companion.md](companion.md), [wsm-menu.md](wsm-menu.md)).
- **Guest watchdog** (`wsm-agent watchdog`, a mode of the one signed agent; on by default): kernel panics, crash
  reports, launchd crash loops (such as `bluetoothd` with no Bluetooth controller), high load and runaway processes
  become rate-limited Windows notifications with a suggested fix, an append-only history
  (`wsmg watchdog status|history`), and a `Mac:` line in `wsm status`. Jobs and processes that WSM turns off or
  freezes on purpose (`wsm-trim.sh`'s list, or disabled in launchd) are not reported
  ([guest-watchdog.md](guest-watchdog.md)).
- **Unattended first boot** (account, locale, SSH, agent) and **unattended privacy grants** for WSM's own helpers
  ([unattended-setup.md](unattended-setup.md), [unattended-grants.md](unattended-grants.md)).
- **SIP toggle for the macOS VM**: "System Integrity Protection" in Manager > Settings > Mac settings, `wsm sip
  status|on|off`, `/api/settings/macos` and `wsmg sip status|off|on`. The value is OpenCore's `csr-active-config`:
  off is 0x67, with the system volume kept sealed. It is off by default for new installs, but nothing changes
  until the user has seen the pros and cons and chosen. With SIP off, the trim really disables and boots out
  Apple's Spotlight helpers instead of freezing them after each start ([sip.md](sip.md)).
- **Visual effects toggle (Liquid Glass)**: "Visual effects (Liquid Glass and transparency)" on the Mac settings
  page, `wsm glass status|on|off`, the `transparency` key of `/api/settings/macos` and `wsmg glass status|on|off`.
  The default is now full: WSM no longer forces Reduce Transparency on in macOS and in simulated iOS devices, so
  macOS 26 and iOS 26 apps show Liquid Glass. The trim, the first-boot setup and the simulator tune follow the
  setting; simulated devices pick a change up when the app is relaunched ([glass.md](glass.md)).
- **`wsmg eas`** for local EAS builds in the guest: an incremental, cached project archive and a cached
  `runtimeversion:resolve`, loaded into an unmodified eas-cli by a preload; a `.easignore` generator driven by the
  workspace graph, with a dry run and checks ([eas-prestage.md](eas-prestage.md)).

### Devices

- **WSM bus**: a multi-channel shared-memory transport (`wsm-bus-pci` + `WsmBus.kext`) ([wsm-bus.md](wsm-bus.md)).
- On top of it: **WSM Speakers / Microphone** (a macOS HAL plug-in bridged to WASAPI), a **USB webcam** fed by Media
  Foundation, keyboards, mice and **game controllers** as Mac HID devices, and **dedicated USB devices** with automatic
  return ([virtual-devices.md](virtual-devices.md)).
- **GPU selection** (experimental) and a diagnosis of the AMD Radeon fault, reported upstream ([amd-gpu.md](amd-gpu.md)).

### Command line and agents

- `wsm` as a macOS shell in any terminal, `wsm exec`, path translation, power verbs, a Windows Terminal profile
  ([mac-shell.md](mac-shell.md)).
- `wsm mcp`: an MCP server for AI agents, behind switches, with an activity log ([agents.md](agents.md)).
- `wsm build`: a MacBuild (`eas build --local`) build in the Mac with a live line per stage and the delta against
  the previous build, a table, diagnostics (Xcode compile cache, arm64 on an Intel guest, memory hold, load, kernel
  panics, a stale local build plugin) and a JSON report; `wsm build history` ([wsm-build.md](wsm-build.md)).
- Keep-awake leases (`/api/vm/busy`): `wsm build` and `wsm exec` keep macOS from being paused as idle while they run.
- `wsm sim`: the iOS Simulator for agents. Tap, swipe, scroll and type in device points (the window and title
  bar are found and measured), boot and list devices, take device screenshots, and measure the frame rate of the
  Simulator window itself (ScreenCaptureKit on the Mac, falling back to CGDisplayStream, the window server's own
  picture of the window, or CGWindowListCreateImage; it says which process captured and whether that process is in
  the GUI session; it flings back and forth for the whole count, many flings per request, and reports the time the
  window was moving; `--method mirror` measures WSM's desktop mirror on Windows instead, from the moment the
  scrolling begins). Swipes and scrolls are sent at a steady 120 Hz (`--hz`) along an ease curve (scrolls fling with
  decelerating speed); taps hover for 30 ms and hold 100 ms after checking the Simulator window is key, with an
  optional `--retry`; a Simulator window left off every display is moved onto the main one
  ([ios-simulator.md](ios-simulator.md)).
- `wsm dev`: a JS dev loop for React Native and Expo apps (Metro on Windows or in the Mac, a synced Mac copy, the
  dev client rebuilt only when its native fingerprint changes, keep-awake, reconnect after sleep), and `wsm dev bench`
  to measure where Metro is faster ([wsm-dev.md](wsm-dev.md)). The Mac side is `wsmg dev` in the guest payload, and
  nothing polls: wsmd's state comes from `GET /api/events`, the app's exit from `caffeinate -w` in the Mac.

### Build and quality

- Linux CI job for the guest test suite (pinned ShellCheck), portable host-model tests
  (`tests/run-host-model-tests.sh`), bus tests (`tests/bus/run.sh`), Windows-stub compile checks.
- Release packaging ships the WinUI Manager self-contained, the guest payload and `wsm-netbridge`, with accurate notices.
- New logo and brand assets (`assets/brand`).

### Not merged yet

- `feature/adaptive-memory`: a memory policy engine for the guest.
- `feature/amd-gpu`: two documentation updates. The AMD fault is an upstream metal2vulkan bug, and AMD works on a
  newer upstream runtime nightly. Not yet verified with WSM's shipped runtime.

## 0.2.6 and earlier

See the upstream project's [releases](https://github.com/mxhm11cr/WSM/releases).
