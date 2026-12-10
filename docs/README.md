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
| [Mac files in Explorer](mac-files.md) | The **WSM Mac** folder in Explorer |
| [Snapshots and backups](snapshots.md) | Restore points, clones, export and import |
| [Notifications](notifications.md) and [link handoff](link-router.md) | Mac notifications as toasts; links opening on the right side |
| [Clipboard](clipboard.md), [drag out](drag-out.md), [taskbar progress](taskbar-progress.md) | Images and rich text, dragging files out of Mac apps, download bars |
| [Global hotkeys](hotkeys.md) | Default shortcuts and how to change them |
| [Running Mac apps on Windows](mac-apps-mirroring.md) | The tray's "Running on the Mac" section |
| [WSM Companion](companion.md) and [the WSM menu](wsm-menu.md) | Windows from the Mac's menu bar; the Mac's WSM switches |
| [Audio](audio.md) | Sound and microphone |
| [AMD GPUs](amd-gpu.md) | Why Radeon cards need a newer GPU runtime, and the test that shows it works |

## Power users and configuration

| Page | What it covers |
|---|---|
| [`wsm.toml`](wsmfile.md) ([schema](wsmfile.schema.json)) | The whole setup in one file; `wsm config` |
| [The Mac's command line](mac-shell.md) | `wsm` as a macOS shell in any terminal |
| [AI agents](agents.md) | `wsm mcp`, switches and the activity log |
| [Networking](networking.md) | NAT, port forwards, a LAN address for the Mac |
| [Adaptive memory](adaptive-memory.md) | The Mac gives unused memory back to Windows while it runs |
| [Resource profiles](resource-profiles.md) | Lean and desktop sizes for the Mac |
| [Host resources](host-resources.md) | Live CPU cap and priority for the VM |
| [Shell integration](shell-integration.md) | Thumbnails, window frames, DPI, drag and drop |
| [Native shared folder](native-storage.md) | One folder for Windows and the Mac through WSM's own kext |
| [Virtual devices](virtual-devices.md) | Speakers, microphone, camera, controllers, dedicated USB |
| [Second display](second-display.md) | Plan and settings for a second Mac display |
| [Camera and microphone study](camera-mic.md) | Earlier feasibility study |
| [Performance](PERFORMANCE.md) | 0.2.6 measurements |

## Developers and architecture

| Page | What it covers |
|---|---|
| [Architecture](architecture.md) | Processes, ports, config locations, guest components, security model |
| [Contributing](../CONTRIBUTING.md) | Building, tests, branch model |
| [Guest-host protocol](guest-host-protocol.md) | The line protocol between guest helpers and `wsmd` |
| [Guest payload `wsmg`](guest-bundle.md) | The versioned guest bundle and its updater |
| [WSM bus](wsm-bus.md) | The shared-memory transport |
| [whp_memprobe](../tools/whp-memprobe/README.md) | The Windows check to run before adaptive memory |
| [Per-window capture](per-window-capture.md) | `wsm_winshot` design and measurements |
| [Window resize](window-resize.md) | Snap/Maximize sync and Accessibility placement |
| [Guest notifications](guest-notifications.md) | The Mac side of notifications |
| [Unattended setup](unattended-setup.md) and [grants](unattended-grants.md) | First-boot provisioning and privacy grants |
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
| [AMD nightly test log](amd-nightly-test-qemu.log) | QEMU log of the RX 5700 run on the newer upstream runtime |
