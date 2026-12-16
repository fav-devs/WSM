# WSM documentation

Start with [Getting started](getting-started.md). The [FAQ](faq.md) and [Troubleshooting](troubleshooting.md)
answer most questions. Each feature page says what was tested and what was not.

## Users

| Page | What it covers |
|---|---|
| [Getting started](getting-started.md) | Requirements, install, first run, opening apps, Desktop mode |
| [FAQ](faq.md) | Licensing, privacy, performance, hardware |
| [Troubleshooting](troubleshooting.md) | Error messages and what to do |
| [App library](app-library.md) | The Mac Apps Start-menu folder, "Add to WSM" for `.dmg`/`.pkg`, app updates |
| [Mac Desktop mode](desktop-mode.md) | The whole macOS desktop in one window or full screen |
| [Full session](full-session.md) | A separate macOS account, signed in full screen |
| [Mac Mode](mac-mode.md) | Dedicating the PC to macOS: opt-in, reversible Defender and DWM changes |
| [Mac files in Explorer](mac-files.md) | The **WSM Mac** folder in Explorer |
| [Snapshots and backups](snapshots.md) | Restore points, clones, export and import |
| [Notifications](notifications.md) and [link handoff](link-router.md) | Mac notifications as toasts; links opening on the right side |
| [Clipboard](clipboard.md), [drag out](drag-out.md), [taskbar progress](taskbar-progress.md) | Images and rich text, dragging files out of Mac apps, download bars |
| [Global hotkeys](hotkeys.md) | Default shortcuts and how to change them |
| [Running Mac apps on Windows](mac-apps-mirroring.md) | The tray's "Running on the Mac" section |
| [WSM Companion](companion.md) and [the WSM menu](wsm-menu.md) | Windows from the Mac's menu bar; the Mac's WSM switches |
| [Audio](audio.md) | Sound and microphone |
| [AMD GPUs](amd-gpu.md) | Why Radeon cards do not work yet |

## Power users and configuration

| Page | What it covers |
|---|---|
| [`wsm.toml`](wsmfile.md) ([schema](wsmfile.schema.json)) | The whole setup in one file; `wsm config` |
| [The Mac's command line](mac-shell.md) | `wsm` as a macOS shell in any terminal |
| [AI agents](agents.md) | `wsm mcp`, switches and the activity log |
| [`wsm build`](wsm-build.md) | MacBuild/EAS builds in the Mac with live stage times, deltas and diagnostics |
| [iOS Simulator automation](ios-simulator.md) | `wsm sim`: tap, swipe, type in device points; screenshots; fps |
| [`wsm dev`](wsm-dev.md) | Fast JS loop for React Native and Expo apps: Metro, sync, dev-client rebuilds by fingerprint |
| [Networking](networking.md) | NAT, port forwards, a LAN address for the Mac |
| [Resource profiles](resource-profiles.md) | Lean and desktop sizes for the Mac |
| [Host resources](host-resources.md) | Live CPU cap and priority for the VM |
| [Shell integration](shell-integration.md) | Thumbnails, window frames, DPI, drag and drop |
| [Native shared folder](native-storage.md) | One folder for Windows and the Mac through WSM's own kext |
| [Virtual devices](virtual-devices.md) | Speakers, microphone, camera, controllers, dedicated USB |
| [Multi-display Desktop mode](multi-display.md) | One real Mac display per Windows monitor (heads 2 and 3 of the vGPU): head plan, settings, sizes and limits, arrangement, pointer routing (experimental, off by default) |
| [Canvas display](canvas-display.md) | Window mode's hidden second display (Step B): settings, how it works, checks (experimental, off by default) |
| [Camera and microphone study](camera-mic.md) | Earlier feasibility study |
| [Performance](PERFORMANCE.md) | 0.2.6 measurements |

## Developers and architecture

| Page | What it covers |
|---|---|
| [Architecture](architecture.md) | Processes, ports, config locations, guest components, security model |
| [Contributing](../CONTRIBUTING.md) | Building, tests, branch model |
| [Guest-host protocol](guest-host-protocol.md) | The line protocol between guest helpers and `wsmd` |
| [Guest payload `wsmg`](guest-bundle.md) | The versioned guest bundle and its updater |
| [Faster local EAS builds](eas-prestage.md) | `wsmg eas`: archive and runtime-version caches for `eas build --local`, `.easignore` generator |
| [WSM bus](wsm-bus.md) | The shared-memory transport |
| [Per-window capture](per-window-capture.md) | `wsm_winshot` design and measurements |
| [Window resize](window-resize.md) | Snap/Maximize sync and Accessibility placement |
| [Guest notifications](guest-notifications.md) | The Mac side of notifications |
| [Guest watchdog](guest-watchdog.md) | Panics, crashes, crash loops and load in the Mac, reported to Windows |
| [Unattended setup](unattended-setup.md) and [grants](unattended-grants.md) | First-boot provisioning and privacy grants |
| [SIP in the VM](sip.md) | The System Integrity Protection toggle: pros and cons, the csr-active-config value, undo |
| [Visual effects](glass.md) | The Liquid Glass / Reduce Transparency toggle for macOS and simulated iOS devices |
| [Manager UI (WinUI 3)](ui-winui.md) | Design rules and code layout of the Manager |
| [Windows integration roadmap](windows-integration-roadmap.md) | Every integration item and its state |

## Reference and history

| Page | What it covers |
|---|---|
| [Changelog](changelog.md) | What changed since the fork |
| [Branding](branding.md) | Name and logo use, repository checklist |
| [WebView2 removal parity](webview-removal-parity.md) | Where each feature of the old web Manager went |
| [Manager feature roadmap](feature-roadmap-ui.md), [UI design](ui-design.md) | Manager planning notes |
| [UI redesign test report](ui-redesign-test-report.md) | Historical, for the removed web Manager |
| [wsmfs test report](mac-files-test-report.md) | Live test of Mac files in Explorer |
| [AMD upstream issue draft](amd-gpu-upstream-issue.md) | Draft report for the upstream GPU project |
