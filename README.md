<p align="center"><img src="assets/brand/wsm-256.png" width="128" alt="WSM logo"></p>
<h1 align="center">WSM</h1>
<p align="center"><strong>Windows Subsystem for macOS</strong><br>Mac apps in their own windows on your Windows desktop, with a Mac that runs quietly in the background.</p>
<p align="center">
<a href="LICENSE"><img src="https://img.shields.io/github/license/fav-devs/WSM" alt="License: Apache-2.0"></a>
<img src="assets/branding/platform-badge.svg" alt="Windows x64 and Windows on ARM64">
<img src="assets/branding/runtime-badge.svg" alt="macOS Tahoe">
</p>

<p align="center">
<a href="docs/getting-started.md">Get started</a> ·
<a href="#what-you-get">Features</a> ·
<a href="#status">Status</a> ·
<a href="docs/architecture.md">Architecture</a> ·
<a href="docs/faq.md">FAQ</a> ·
<a href="docs/troubleshooting.md">Troubleshooting</a> ·
<a href="docs/README.md">All docs</a>
</p>

WSM runs macOS 26 (Tahoe) in a hardware-accelerated virtual machine that you never have to look at. You open a Mac
app from the Start menu, and it appears as a normal Windows window with its own taskbar button. When you want the
whole Mac, open it in one window, full screen, or as its own signed-in session. Everything runs on your PC, and
nothing about you is sent anywhere.

> **Status: in active development.** The core (per-app windows, the app library, Xcode and iOS Simulator) comes from
> the 0.2.6 release and is in daily use. Much of the newer work in this repository is written and unit-tested but
> has **not yet run on a real Windows PC with a Mac guest**. The [status table](#status) marks each feature honestly.

<p align="center"><img src="docs/media/s4.png" width="820" alt="Xcode running as a Windows window on the Windows 11 desktop"></p>

## What you get

| Area | What it does | Docs |
|---|---|---|
| **Mac apps as Windows windows** | Each Mac window is its own Windows window: taskbar button, icon, Alt+Tab, Snap, Maximize to the work area, title-bar double-click, resizing from every edge. Each window keeps its own position, sheets and dialogs stay with their window, and the Mac's screen grows to fit your largest monitor. Captured per window, so covered windows still draw correctly. | [per-window-capture](docs/per-window-capture.md), [window-resize](docs/window-resize.md) |
| **The whole Mac when you want it** | *Desktop mode* puts the macOS desktop in one window or full screen (Ctrl+Alt+M). A *full session* signs in to a separate macOS account, full screen, like switching to another PC. | [desktop-mode](docs/desktop-mode.md), [full-session](docs/full-session.md) |
| **App library** | Install from the Manager, from a `.dmg`/`.pkg`/`.app` in Explorer ("Add to WSM"), or with Homebrew. A **Mac Apps** folder in the Start menu stays in sync. Apps can update themselves on a schedule you set, with rollback. | [app-library](docs/app-library.md) |
| **Native Manager** | A WinUI 3 app (.NET 9, Windows App SDK) for setup, apps, settings, snapshots, networking and devices. It does not need WebView2. | [ui-winui](docs/ui-winui.md) |
| **One config file** | `wsm.toml` describes the whole setup: VM size, apps, links, shortcuts, network, guest provisioning. `wsm config validate / diff / apply / export / rollback`. | [wsmfile](docs/wsmfile.md) |
| **Files both ways** | Windows drives in the Mac under `~/Windows`. The Mac's home folder in Explorer as **WSM Mac**. Native shared folders (one folder, several, or every drive, with Windows system folders read-only) at near-local speed through WSM's own kernel extension and a shared-memory device, without network sharing. | [mac-files](docs/mac-files.md), [native-storage](docs/native-storage.md) |
| **Windows integration** | Tray menu, global hotkeys, live CPU caps for the VM, taskbar thumbnails, drag and drop, clipboard text, images and rich text, download progress and Dock badges on the taskbar. | [shell-integration](docs/shell-integration.md), [hotkeys](docs/hotkeys.md), [host-resources](docs/host-resources.md), [clipboard](docs/clipboard.md), [drag-out](docs/drag-out.md) |
| **Notifications and links** | Mac notifications become Windows toasts. Links clicked in the Mac can open in your Windows browser, by rules you set, and the other way round. | [notifications](docs/notifications.md), [link-router](docs/link-router.md) |
| **Snapshots and backups** | Restore points, clones for experiments, and verified export/import of a restore point to a USB drive or NAS. | [snapshots](docs/snapshots.md) |
| **Memory that follows use** | *Adaptive memory*: a balloon driver in WSM's kext gives memory macOS is not using back to Windows while the Mac runs, and grows it again the moment a build needs it. Optional profiles start the Mac lean for app windows and larger for the desktop. | [adaptive-memory](docs/adaptive-memory.md), [resource-profiles](docs/resource-profiles.md) |
| **Networking** | NAT by default (nothing can reach the Mac), port forwards, or a real LAN address through a bridged adapter. | [networking](docs/networking.md) |
| **Command line and agents** | `wsm` gives a macOS shell in any terminal, like `wsl`. `wsm mcp` lets MCP-capable AI agents use the Mac, behind switches, with an activity log. | [mac-shell](docs/mac-shell.md), [agents](docs/agents.md) |
| **Inside the Mac** | One versioned guest payload (`wsmg`) that updates itself, a menu-bar Companion that shows Windows from the Mac, and running Mac apps mirrored in the tray. | [guest-bundle](docs/guest-bundle.md), [companion](docs/companion.md), [mac-apps-mirroring](docs/mac-apps-mirroring.md), [wsm-menu](docs/wsm-menu.md) |
| **Unattended setup** | First-boot provisioning (account, locale, SSH, agent) and the macOS privacy grants WSM's helpers need, without clicking through dialogs. | [unattended-setup](docs/unattended-setup.md), [unattended-grants](docs/unattended-grants.md) |
| **Virtual devices** | A shared-memory bus between Windows and the Mac for sound, microphone, camera, game controllers and dedicated USB devices. Windows keeps the hardware. | [wsm-bus](docs/wsm-bus.md), [virtual-devices](docs/virtual-devices.md) |

## Screenshots

| | |
|---|---|
| ![GarageBand on the Windows desktop](docs/media/s3.png) | ![Mac App Store on the Windows desktop](assets/screenshots/s2.png) |
| GarageBand next to Windows apps | The Mac App Store |
| ![Safari on the Windows desktop](assets/screenshots/s1.png) | ![The WSM Manager, Apps page](docs/media/ui-winui/apps.png) |
| Safari | The Manager (WinUI 3) |

Videos: [iOS Simulator](docs/media/ios.mp4) · [Xcode](docs/media/xcode.mp4) · [GarageBand](docs/media/garage.mp4) ·
[Safari](assets/videos/safari.mp4) · [App library](assets/videos/library.mp4). A community screenshot of
[Logic Pro](docs/media/logicpro.webp). Results vary by app.

## Quick start

### Requirements

| | |
|---|---|
| Windows | Windows 11, or Windows 10 21H2 or newer, on an Intel or AMD **x64** PC. Windows 11 on ARM64 installs the same build but runs macOS in software emulation (TCG), several times slower. |
| Virtualization | Virtualization enabled in the firmware (BIOS/UEFI) and the **Windows Hypervisor Platform** (WHPX) feature turned on. |
| GPU | A Vulkan-capable GPU. NVIDIA is the tested path. AMD Radeon needs a newer GPU runtime than the one WSM ships today; see [amd-gpu](docs/amd-gpu.md). |
| Memory | 6 GB minimum. 8 GB or more for Xcode. 16 GB for the iOS Simulator, with at least 8 GB given to the Mac. |
| Disk | An SSD. Setup checks for about 60 GB free: the macOS installer image (13-20 GB) plus the Mac's disk, which is about 20 GB after setup and grows with your apps. |
| Other | An internet connection for setup, which downloads macOS from Apple. Windows' OpenSSH client (an optional feature, normally installed). |

### Install

- **Installer:** releases of this repository are listed under [Releases](https://github.com/fav-devs/WSM/releases).
  Until one is published there, build the installer yourself (next point). The 0.2.6 installer published by the
  upstream project installs the 0.2.6 code, not this repository.
- **From source:** see [CONTRIBUTING.md](CONTRIBUTING.md#building). In short: CMake + MSVC for the native parts,
  the .NET 9 SDK for the Manager, `packaging\build-release.ps1` to stage a release, and Inno Setup to turn
  `packaging\wsm-setup.iss` into `WSM-Setup-<version>.exe`.

### First run

1. Open **WSM** from the Start menu. The setup wizard checks the PC, asks how much CPU and memory to give the
   Mac, shows Apple's license for you to accept, then downloads and installs macOS.
2. Setup takes about 40-60 minutes on an SSD with hardware acceleration. It can be resumed if it stops.
3. When the Manager shows **Apps**, the Mac is ready.

### Open a Mac app

- Click an app on the Manager's **Apps** page, or open it from **Start > Mac Apps**.
- Install more: **Install app** in the Manager, or right-click a `.dmg`/`.pkg`/`.app` in Explorer and choose **Add to WSM**.
- Pin it to the taskbar like any Windows app. If the Mac was paused, it resumes when you open an app.

### Use Desktop mode

Press **Ctrl+Alt+M**, click **Open Mac desktop** in the Manager, choose **Mac Desktop** in the tray menu, or run
`wsm desktop`. Press Ctrl+Alt+M
again to go back to app windows. Ctrl+Alt+Win releases the keyboard when full screen. Details:
[desktop-mode.md](docs/desktop-mode.md). The step-by-step guide is [docs/getting-started.md](docs/getting-started.md).

## How it works

```mermaid
flowchart LR
  subgraph Windows["Windows host"]
    Manager["WinUI Manager"]
    Tray["Tray and hotkeys"]
    CLI["wsm.exe / wsmlaunch.exe"]
    Wsmd["wsmd daemon<br/>HTTP API 127.0.0.1:17421"]
    Comp["Compositor<br/>one window per Mac window"]
    Dav["WebDAV share<br/>127.0.0.1:17422 (legacy)"]
    Fs["wsmfs<br/>Mac files in Explorer"]
  end
  subgraph VM["QEMU + WHPX (reims-vgpu)"]
    subgraph Mac["macOS guest"]
      Ssh["sshd + wsm agent"]
      Shot["wsm_winshot<br/>per-window capture"]
      Wsmg["wsmg payload, Companion"]
      Kext["WsmBus / WsmFs kexts<br/>balloon, devices, files"]
      Memd["wsm-memd<br/>memory policy"]
    end
    Bus["wsm-bus-pci / wsm-fs-pci<br/>shared memory"]
    Vnc["VNC :5915, QMP socket"]
  end
  Manager --> Wsmd
  Tray --> Wsmd
  CLI --> Wsmd
  Wsmd --> Comp
  Wsmd -- "SSH 127.0.0.1:2222" --> Ssh
  Wsmd -- "frames, SSH tunnel to :4445" --> Shot
  Wsmd -- "input, screen, power" --> Vnc
  Wsmd --> Bus --> Kext
  Memd --> Kext
  Ssh -- "~/Windows" --> Dav
  Fs -- "SFTP" --> Ssh
```

The daemon `wsmd` owns the VM. It talks to macOS over SSH with a per-PC key, reads each Mac window through the
`wsm_winshot` helper, and hands frames to the compositor, which draws every Mac window as its own Windows window.
Input goes back through QEMU. Newer channels use shared memory instead of the network: the WSM bus for devices and adaptive memory, and
WSM's own file-system kext for the native shared folder. Every listener binds to `127.0.0.1` only. Full picture:
[docs/architecture.md](docs/architecture.md).

## How WSM differs

WSM is a Windows-first frontend. It treats the Mac as a subsystem that serves app windows, not as a desktop in
a box, and puts its effort into the parts where Windows and macOS meet: windows, files, links, notifications,
devices and configuration.

- **Built on an open stack.** The virtual GPU ([reims-vgpu](https://github.com/steelbrain/reims-vgpu) with
  [metal2vulkan](https://github.com/steelbrain/metal2vulkan)), [QEMU](https://www.qemu.org/),
  [OpenCore](https://github.com/acidanthera/OpenCorePkg) and [EDK2](https://github.com/tianocore/edk2) do the hard
  virtualization work. WSM would not exist without them. GPU bugs are reported upstream to them, with our data.
- **Where it came from.** This project started from [mxhm11cr/WSM](https://github.com/mxhm11cr/WSM) at its 0.2.6
  release. That release gave it per-app windows, the setup wizard, the app library and the Xcode and iOS
  Simulator work. Since then it has added the native Manager, `wsm.toml`, Desktop mode and full sessions, Mac files
  in Explorer, the native shared folder, snapshots, networking, notifications and links, the WSM bus, and more
  ([changelog](docs/changelog.md)).
- **Related projects.** [Reims-Go](https://github.com/Nwflower/Reims-Go) is an independent frontend for the same
  runtime that shows a full macOS desktop in a VM window. Its unattended setup informed WSM's first-boot
  provisioning ([unattended-setup.md](docs/unattended-setup.md)).
- **Compared with a plain VM:** you get per-app windows, Start menu entries, file and clipboard integration, and
  a background lifecycle (pause when idle, resume on demand). You still get the whole desktop when you want it.

## Status

**Stable** has shipped in a release and is in regular use. **Experimental** is merged and built but has not
been run end to end on a real Windows PC with a Mac guest, or has only partial live runs; the *Tested* column
says how far it got. **Planned** is not merged, or exists only as a study.

| Feature | Status | Tested |
|---|---|---|
| Per-app windows, taskbar, fullscreen | Stable | 0.2.6 release |
| App library, `.dmg`/`.pkg`/`.app` install, System Apps | Stable | 0.2.6 release |
| Xcode first-launch setup, iOS Simulator | Stable | 0.2.6 release |
| Clipboard text, `~/Windows` drives (WebDAV), idle pause/resume | Stable | 0.2.6 release |
| Setup wizard (download and install macOS from Apple) | Stable | 0.2.6 release |
| WinUI 3 Manager | Experimental | Runs on Windows against the daemon and a mock; smoke script |
| Per-window capture (`wsm_winshot`) | Experimental | Guest helper verified in a live Mac; host path on by default |
| Mac files in Explorer (`wsmfs`) | Experimental | Live test on Windows 11 against a live Mac |
| Native shared folder (WsmFs kext + `wsm-fs-pci`), drives mode | Experimental | Runs on the owner's Mac; manual, reversible install scripts |
| Full macOS session | Experimental | Steps exercised live by hand; daemon path not run live |
| Desktop mode | Experimental | Unit and render tests on Windows; not run against the VM |
| Global hotkeys | Experimental | Real `RegisterHotKey` tests on Windows |
| Window snap/resize sync, Accessibility placement, work-area maximize, per-window positions | Experimental | Unit tests; not run live |
| `wsm.toml` and `wsm config` | Experimental | Engine unit-tested on Linux; Windows untested |
| Mac Apps Start-menu folder, "Add to WSM", app updates | Experimental | Unit-tested on Linux; Windows and macOS untested |
| Snapshots, clones, backup export/import | Experimental | Unit tests with scratch disks; not run on a real Mac disk |
| Resource profiles | Experimental | Unit tests; daemon job not run against a VM |
| Host resource caps, tray, thumbnails, DPI | Experimental | Unit tests and probes; not run with real Mac windows |
| Bridged networking and port forwards | Experimental | Unit tests and a scratch QEMU; no real adapter |
| Notifications to toasts, link handoff | Experimental | Both sides unit-tested; not run in macOS 26 |
| Clipboard images and rich text, drag out, taskbar progress | Experimental | Pure parts unit-tested on Linux |
| Guest payload `wsmg`, Companion, Mac apps in the tray | Experimental | Linux tests; wired into the daemon, not run on a Mac |
| `wsm` shell and `wsm mcp` for agents | Experimental | Unit-tested on Linux |
| Unattended first boot and privacy grants | Experimental | Linux tests with mocked macOS tools |
| WSM bus, sound, microphone, camera, input, dedicated USB | Experimental | Linux tests only; QEMU device and kext not yet compiled for the target |
| GPU selection | Experimental | Unit tests |
| Adaptive memory (balloon, `wsm-memd`) | Experimental | Linux tests only; QEMU part not compiled yet; `tools/whp-memprobe` is the first Windows check |
| Shared folders page in the Manager (`/api/wsmfs`) | Planned | On `feature/native-storage`, not merged; tested live there |
| Second Mac display | Planned | Settings and QEMU arguments in; reader and window not written |
| AMD Radeon GPUs | Planned | Works on the newer upstream runtime (verified on an RX 5700); WSM's QEMU patches are rebased onto it on `feature/amd-gpu`, not merged or shipped yet ([amd-gpu.md](docs/amd-gpu.md)) |
| File clipboard, per-app jump lists, `/Applications` in Explorer | Planned | Not written |
| Bluetooth LE bridge, Wi-Fi | Planned | Study only |

## Roadmap

1. **Validate what is merged.** Run the Experimental items on a Windows PC with a Mac guest, in the order in
   [windows-integration-roadmap.md](docs/windows-integration-roadmap.md#suggested-order): `wsm.toml` and the app
   library, then the guest payload, then the WSM bus and devices on a disposable VM.
2. **Publish a release of this repository** with its own installer and update channel.
3. **Adaptive memory:** run `tools/whp-memprobe` on a PC, then the balloon on a disposable VM
   ([adaptive-memory.md](docs/adaptive-memory.md#first-runs)), then a Manager page for it.
4. **AMD GPUs:** ship the newer upstream GPU runtime with WSM's rebased QEMU patches (`feature/amd-gpu`), then
   re-test NVIDIA on the same build.
5. **Shared folders in the Manager:** merge `feature/native-storage` and turn the manual install into a setting.
6. **Next integration work:** a second Mac display, files on the clipboard, per-app jump lists.

## FAQ

**Is this legal?** WSM is software you run on your own PC; it does not include macOS. Setup downloads macOS from
Apple, and you accept Apple's license during setup. Apple's macOS license permits running macOS only on
Apple-branded hardware. Whether and how you use macOS is your responsibility. More in [docs/faq.md](docs/faq.md).

**Does WSM sign in to my Apple Account?** No. Setup skips the Apple Account screen and never enters or submits
Apple ID credentials. You sign in yourself, if you want to, inside the Mac.

**What leaves my PC?** No telemetry, no accounts, no analytics. The only network traffic is what you would expect:
the macOS download from Apple, a daily check for WSM updates, app downloads and updates from the sources you choose,
and whatever the Mac apps you run do themselves.

**How fast is it?** On a hardware-accelerated x64 PC with an NVIDIA GPU, app windows stream at about 60 fps with
about 30 ms from key press to picture ([PERFORMANCE.md](docs/PERFORMANCE.md)). It is a virtual machine: heavy
CPU or GPU work is slower than on a real Mac, and on Windows on ARM64 it is several times slower.

**Why not my AMD card yet?** With the GPU runtime WSM ships today, the Vulkan device is lost on the Mac's first draw
on a Radeon. It is a known upstream bug in the Metal-to-Vulkan layer, already fixed there: a newer upstream runtime
runs macOS on an RX 5700 here. WSM needs to ship that runtime first. Until then, keep the Mac on an NVIDIA GPU. [docs/amd-gpu.md](docs/amd-gpu.md) has the diagnosis and the upstream report.

More questions: [docs/faq.md](docs/faq.md). Problems: [docs/troubleshooting.md](docs/troubleshooting.md).

## Contributing, support and security

- [CONTRIBUTING.md](CONTRIBUTING.md): how to build, test, and how branches work (`feature/*` into `feature/all`).
- [SUPPORT.md](SUPPORT.md): how to report a problem with a diagnostic report.
- [SECURITY.md](SECURITY.md): report vulnerabilities privately, not in a public issue.
- [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).

## License and attribution

WSM's own code and documentation are licensed under [Apache-2.0](LICENSE). Keep the copyright, license and
attribution notices, including [NOTICE](NOTICE), and mark your changes as the license requires. Third-party
components keep their own licenses: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and
[LICENSES/third-party](LICENSES/third-party). Media, third-party app interfaces and trademarks are not relicensed.

WSM builds on QEMU, reims-vgpu, metal2vulkan, OpenCore, EDK2, maclator, rebar, .NET, the Windows App SDK and the
Windows Community Toolkit, and it started from the WSM project by mxhm11cr. Thank you to all of them.
macOS, Mac and Xcode are trademarks of Apple Inc.; Windows is a trademark of Microsoft Corporation. WSM is an
independent project and is not affiliated with or endorsed by Apple or Microsoft.
