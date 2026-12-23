<p align="center"><img src="assets/brand/wsm-256.png" width="128" alt="WSM logo"></p>
<h1 align="center">WSM</h1>
<p align="center"><strong>Windows Subsystem for macOS</strong><br>Mac apps in their own windows on your Windows desktop, with a Mac that runs quietly in the background.</p>
<p align="center">
<a href="https://github.com/fav-devs/WSM/releases/latest"><img src="https://img.shields.io/github/v/release/fav-devs/WSM?style=for-the-badge&label=Release" alt="Latest release"></a>
<a href="https://github.com/fav-devs/WSM/releases"><img src="https://img.shields.io/github/downloads/fav-devs/WSM/total?style=for-the-badge&label=Downloads" alt="Total downloads"></a>
<a href="https://github.com/fav-devs/WSM/actions"><img src="https://img.shields.io/github/actions/workflow/status/fav-devs/WSM/ci.yml?branch=main&style=for-the-badge&label=CI" alt="CI"></a>
<a href="LICENSE"><img src="https://img.shields.io/github/license/fav-devs/WSM?style=for-the-badge" alt="License: Apache-2.0"></a>
</p>

<p align="center">
<a href="#download">Download</a> ·
<a href="#requirements">Requirements</a> ·
<a href="#installation">Installation</a> ·
<a href="#what-you-get">Features</a> ·
<a href="#status">Status</a> ·
<a href="#faq">FAQ</a> ·
<a href="#having-issues">Having issues?</a>
</p>

> [!IMPORTANT]
> <details>
> <summary><b>Read this before installing 0.3.0 (click to open)</b></summary>
>
> - The installer is **not signed**, so Windows SmartScreen warns before running it.
> - The 0.3.0 installer has **not been install-tested on a clean PC** yet.
> - macOS kernel panics have been recorded more than once on the test Mac. The cause is not confirmed.
> - Large iOS builds are slower than on a modern Mac, and the Simulator does not yet scroll at a steady 60 fps.
> </details>

WSM runs macOS 26 (Tahoe) in a hardware-accelerated virtual machine that you never have to look at. You open a Mac
app from the Start menu, and it appears as a normal Windows window with its own taskbar button. When you want the
whole Mac, open it in one window, full screen, or as its own signed-in session. Everything runs on your PC, with no
telemetry.

<p align="center"><img src="docs/media/s4.png" width="820" alt="Xcode running as a Windows window on the Windows 11 desktop"></p>

## Download

| Your PC | Download |
|---|---|
| Windows 11, or Windows 10 21H2 or newer, **x64** | [![Download for Windows x64](https://img.shields.io/badge/Download%20latest-Windows%20x64-0078D4?style=for-the-badge)](https://github.com/fav-devs/WSM/releases/latest) |
| Windows 11 on **ARM64** | The same installer. macOS runs in software emulation, several times slower. |
| Older builds | [All releases](https://github.com/fav-devs/WSM/releases) |

macOS is not part of the download. Setup gets it from Apple on your PC.

## Requirements

| | Needed |
|---|---|
| 🪟 **Windows** | Windows 11, or Windows 10 21H2 or newer |
| 🧠 **Processor** | Intel or AMD x64 (ARM64 works, slowly), with virtualization turned on in the BIOS/UEFI |
| ⚙️ **Windows feature** | **Windows Hypervisor Platform**: press Win+R, run `OptionalFeatures.exe`, tick it and restart |
| 🎮 **GPU** | Vulkan-capable. NVIDIA works, and so does AMD Radeon (tested on an RX 5700, with Metal 3): [amd-gpu](docs/amd-gpu.md) |
| 💾 **Memory** | 6 GB minimum · 8 GB or more for Xcode · 16 GB for the iOS Simulator, with at least 8 GB given to the Mac |
| 🗄️ **Disk** | SSD with about 60 GB free for setup. The Mac's disk starts around 20 GB and grows with your apps |
| 🌐 **Other** | Internet for setup, and Windows' OpenSSH client (optional feature, normally installed) |

## Installation

1. [Download](#download) `WSM-Setup-<version>.exe` and run it.
2. Open **WSM** from the Start menu. The setup wizard checks the PC, asks how much CPU and memory to give the Mac,
   shows Apple's license for you to accept, then downloads and installs macOS.
3. Wait. Setup takes about 40-60 minutes on an SSD with hardware acceleration, and can be resumed if it stops.
4. When the Manager shows **Apps**, the Mac is ready. Click an app there, or open it from **Start > Mac Apps**.

The step-by-step guide is [docs/getting-started.md](docs/getting-started.md). To build from source, see
[CONTRIBUTING.md](CONTRIBUTING.md#building).

<details>
<summary><b>Updating</b></summary>

Quit WSM from the tray and run the new installer over the same installation. Your Mac, apps and settings are kept;
macOS is not downloaded again.
</details>

<details>
<summary><b>Uninstalling</b></summary>

Shut the Mac down, then *Settings > Apps > Installed apps > WSM > Uninstall*. The Mac's disk and settings under
`runtime\` stay in the install folder until you delete it, which frees 20 GB or more.
</details>

<details>
<summary><b>Backup and restore</b></summary>

With the Mac shut down, make a restore point in **Manager > Mac > Snapshots** or with
`wsm snapshot create --name "before update"`. To keep a copy outside the PC, export it: [snapshots](docs/snapshots.md).
</details>

<details>
<summary><b>Desktop mode (the whole Mac)</b></summary>

Press **Ctrl+Alt+M**, choose **Mac Desktop** in the tray menu, or run `wsm desktop`. Press Ctrl+Alt+M again to go
back to app windows. Ctrl+Alt+Win releases the keyboard when full screen: [desktop-mode](docs/desktop-mode.md).
</details>

## What you get

| Area | What it does | Docs |
|---|---|---|
| **Mac apps as Windows windows** | Each Mac window is its own Windows window: taskbar button, icon, Alt+Tab, Snap and Maximize. Captured per window, so covered windows still draw correctly. | [per-window-capture](docs/per-window-capture.md), [window-resize](docs/window-resize.md) |
| **The whole Mac when you want it** | *Desktop mode* puts the macOS desktop in one window or full screen (Ctrl+Alt+M). A *full session* signs in to a separate macOS account, full screen, like switching to another PC. | [desktop-mode](docs/desktop-mode.md), [multi-display](docs/multi-display.md), [full-session](docs/full-session.md) |
| **App library** | Install from the Manager, from a `.dmg`/`.pkg`/`.app` in Explorer ("Add to WSM"), or with Homebrew. A **Mac Apps** folder in the Start menu stays in sync. Apps can update themselves on a schedule you set, with rollback. | [app-library](docs/app-library.md) |
| **Native Manager** | A WinUI 3 app (.NET 9, Windows App SDK) with six areas in the sidebar: Apps, Mac, Resources, Files & Network, Devices & Notifications, and Settings. It does not need WebView2. | [ui-winui](docs/ui-winui.md) |
| **One config file** | `wsm.toml` describes the whole setup: VM size, apps, links, shortcuts, network, guest provisioning. `wsm config validate / diff / apply / export / rollback`. | [wsmfile](docs/wsmfile.md) |
| **Files both ways** | Windows drives in the Mac under `~/Windows`. The Mac's home folder in Explorer as **WSM Mac**. An optional native shared folder through WSM's own kernel extension and a shared-memory device, without network sharing. | [mac-files](docs/mac-files.md), [native-storage](docs/native-storage.md) |
| **Windows integration** | Tray menu, global hotkeys, live CPU caps for the VM, taskbar thumbnails, drag and drop, clipboard text, images and rich text, download progress and Dock badges on the taskbar. | [shell-integration](docs/shell-integration.md), [hotkeys](docs/hotkeys.md), [host-resources](docs/host-resources.md), [clipboard](docs/clipboard.md), [drag-out](docs/drag-out.md) |
| **Notifications and links** | Mac notifications become Windows toasts. Links clicked in the Mac can open in your Windows browser, by rules you set, and the other way round. | [notifications](docs/notifications.md), [link-router](docs/link-router.md) |
| **Snapshots and backups** | Restore points, clones for experiments, and verified export/import of a restore point to a USB drive or NAS. | [snapshots](docs/snapshots.md) |
| **Resources** | Size the Mac at setup. Optional profiles start it lean for app windows and larger for the desktop. | [resource-profiles](docs/resource-profiles.md) |
| **Networking** | NAT by default (nothing can reach the Mac), port forwards, or a real LAN address through a bridged adapter. | [networking](docs/networking.md) |
| **macOS switches** | System Integrity Protection, Liquid Glass and virtual Bluetooth can be turned on or off, from the Manager or `wsm`. | [sip](docs/sip.md), [glass](docs/glass.md), [virtual-devices](docs/virtual-devices.md) |
| **Command line and agents** | `wsm` gives a macOS shell in any terminal, like `wsl`. `wsm mcp` lets MCP-capable AI agents use the Mac, behind switches, with an activity log. | [mac-shell](docs/mac-shell.md), [agents](docs/agents.md), [ios-simulator](docs/ios-simulator.md) |
| **React Native / Expo dev loop** | `wsm dev` hot-reloads your app in the iOS Simulator as you edit on Windows: Metro, a synced Mac copy, and a dev-client rebuild only when the native fingerprint changes. | [wsm-dev](docs/wsm-dev.md) |
| **Inside the Mac** | One versioned guest payload (`wsmg`) that updates itself, a menu-bar Companion that shows Windows from the Mac, and running Mac apps mirrored in the tray. | [guest-bundle](docs/guest-bundle.md), [companion](docs/companion.md), [mac-apps-mirroring](docs/mac-apps-mirroring.md), [wsm-menu](docs/wsm-menu.md) |
| **Unattended setup** | First-boot provisioning (account, locale, SSH, agent) and the macOS privacy grants WSM's helpers need, without clicking through dialogs. | [unattended-setup](docs/unattended-setup.md), [unattended-grants](docs/unattended-grants.md) |
| **Virtual devices** | A shared-memory bus between Windows and the Mac for sound, microphone, camera, game controllers and dedicated USB devices. Windows keeps the hardware. | [wsm-bus](docs/wsm-bus.md), [virtual-devices](docs/virtual-devices.md) |
| **macOS 27 (experimental)** | Build macOS 27 from a running macOS 26 with Liberator's kit, next to 26 on the same disk, then remove 26 to get the space back. Started from the Manager (Settings > macOS 27) or `wsm macos27 build`; every step runs in the Mac through `wsmg macos27`. | [macos27](docs/macos27.md) |

### Uninstalling

Save your Mac documents, then uninstall WSM from **Settings > Apps > Installed apps** in Windows. The uninstaller:

- stops the macOS runtime and closes WSM;
- removes WSM's program files, its Start menu and Desktop shortcuts, the shortcut of every Mac app, taskbar pins of WSM and of Mac apps, its `.dmg`, `.pkg` and `.app` file associations and its startup entry;
- removes what WSM keeps outside its folder: the copy of the runtime's SSH key in `%LOCALAPPDATA%\WSM`, and its streamed frame, update downloads and diagnostic reports in `%TEMP%`, as well as its logs and the WSM window's browser cache;
- asks whether to delete the macOS runtime as well (macOS, the Mac apps in it, their documents and the downloaded installer). Choose **No** to keep it for a later installation in the same folder; a silent uninstall always keeps it.

WSM installs no Windows service, scheduled task or driver, and writes only to your user account (`HKCU`). Windows Hypervisor Platform stays on; turn it off in **Turn Windows features on or off** if nothing else uses it.

If you kept the runtime, it stays in the WSM folder (`%LOCALAPPDATA%\Programs\WSM` by default): `runtime` holds macOS and its settings, `cache` the downloads and tools. If you moved the runtime with **Choose storage location**, its disk and installer are in the folder named in `runtime\config\storage-path.txt`. Delete those folders to remove everything.

## Screenshots

| | |
|---|---|
| ![GarageBand on the Windows desktop](docs/media/s3.png) | ![Mac App Store on the Windows desktop](assets/screenshots/s2.png) |
| GarageBand next to Windows apps | The Mac App Store |
| ![Safari on the Windows desktop](assets/screenshots/s1.png) | ![The WSM Manager, Apps page](docs/media/ui-winui/apps.png) |
| Safari | The Manager (WinUI 3): installed Mac apps |

Videos: [iOS Simulator](docs/media/ios.mp4) · [Xcode](docs/media/xcode.mp4) · [GarageBand](docs/media/garage.mp4) ·
[Safari](assets/videos/safari.mp4) · [App library](assets/videos/library.mp4). A community screenshot of
[Logic Pro](docs/media/logicpro.webp). Results vary by app.

## Status

This is the state of **WSM 0.3.0**, the current release. Everything except **Planned** is in it.

**Stable** is in regular use. **Run live** is newer work that has been run on a real Windows PC with a Mac guest, but
not yet by many people. **Experimental** is built and tested in pieces, but not run end to end. **Planned** is not
written, or exists only as a study.

| Feature | Status | Tested |
|---|---|---|
| Per-app windows, taskbar, fullscreen | Stable | In regular use |
| App library, `.dmg`/`.pkg`/`.app` install, System Apps | Stable | In regular use |
| Xcode first-launch setup, iOS Simulator | Stable | In regular use |
| Clipboard text, `~/Windows` drives (WebDAV), idle pause/resume | Stable | In regular use |
| Setup wizard (download and install macOS from Apple) | Stable | Not yet re-tested with the 0.3.0 installer |
| WinUI 3 Manager | Stable | In use on Windows 11; smoke script draws every page |
| Per-window capture (`wsm_winshot`) | Stable | On by default, in regular use |
| Mac files in Explorer (`wsmfs`) | Experimental | Live test on Windows 11 against a live Mac |
| Native shared folder (WsmFs kext + `wsm-fs-pci`) | Stable | Mounted in the Mac and used to move files |
| Full macOS session | Experimental | Steps exercised live by hand; daemon path not run live |
| Desktop mode | Experimental | Unit and render tests on Windows; not run against the VM |
| Global hotkeys | Experimental | Real `RegisterHotKey` tests on Windows |
| Window snap and resize sync | Run live | Snap and letterboxing checked on Windows 11 |
| `wsm.toml` and `wsm config` | Run live | `diff` and `apply` used on Windows; not every setting tried |
| Mac Apps Start-menu folder, "Add to WSM", app updates | Experimental | Unit-tested on Linux; Windows and macOS untested |
| Snapshots, clones, backup export/import | Experimental | A restore point was made of a real Mac disk; restore, clone and export not tried |
| Resource profiles | Experimental | Unit tests; daemon job not run against a VM |
| Host resource caps, tray, thumbnails, DPI | Experimental | Unit tests and probes; not run with real Mac windows |
| Port forwards, and waking the Mac on connect | Run live | Reached over Tailscale from the PC, with the wake approval |
| Bridged networking | Experimental | Unit tests and a scratch QEMU; no real adapter |
| Notifications to toasts, link handoff | Experimental | Both sides unit-tested; not run in macOS 26 |
| Clipboard images and rich text, drag out, taskbar progress | Experimental | Pure parts unit-tested on Linux |
| Guest payload `wsmg` | Stable | Installed and updated many times; `wsmg doctor` passes |
| Companion, Mac apps in the tray | Experimental | Linux tests; not checked end to end |
| Guest watchdog | Run live | Forced crash detected in the Mac |
| SIP and Liquid Glass switches | Run live | Changed on a real guest |
| `wsm sim` (Simulator control and frame rate) | Run live | Screenshots and frame rate measured in the Mac |
| `wsmg eas` archive cache | Experimental | Tests pass on the Mac; no real EAS build yet |
| `wsm` shell | Stable | Used daily to run commands in the Mac |
| `wsm mcp` for agents | Experimental | Unit-tested on Linux |
| `wsm dev` (Expo/React Native dev loop) | Experimental | Unit-tested; project sync to the Mac run live; hot reload not seen working |
| Unattended first boot and privacy grants | Experimental | Linux tests with mocked macOS tools |
| WSM bus (shared memory between Windows and the Mac) | Run live | Kext loaded and device present in the Mac |
| Sound, microphone, camera, input, dedicated USB | Experimental | Not verified end to end; USB pass-through needs a driver install |
| macOS 27 build (`wsm macos27`) | Experimental | Merged from WSM 0.2.9, with a switch back to macOS 26; not yet run on this fork |
| AMD Radeon GPUs | Run live | Radeon RX 5700 with Metal 3; other AMD cards not tested ([amd-gpu](docs/amd-gpu.md)) |
| GPU selection | Experimental | Unit tests |
| Adaptive memory | Run live | Running in the Mac; Windows does not reclaim the freed memory on every setup |
| File clipboard, per-app jump lists, `/Applications` in Explorer | Planned | Not written |
| Bluetooth LE bridge, Wi-Fi | Planned | Study only |

### What is the macOS password?

WSM creates the macOS user `wsm` with a random password and signs in automatically. When a Mac app asks for an administrator password, open WSM's **Settings > Runtime password** and select **Show**; you can change it there too.

### Does it run on Windows 10?

Yes, Windows 10 21H2 or newer (and Windows 11), with Windows Hypervisor Platform turned on.

### Windows Defender warns about WSM

WSM's installer and programs are not code-signed yet, so SmartScreen and some antivirus products flag them as unknown. Download WSM only from this repository's Releases page.

### My GPU is refused, or setup stops at 42 %

macOS's GPU acceleration (reims-vgpu) needs a Vulkan 1.3 driver with a few features older integrated GPUs lack (Intel UHD 6xx, some Iris Xe drivers). WSM then switches to compatible graphics (VMware SVGA, no acceleration) by itself; Settings > Graphics shows which one is in use and switches back.

If macOS Recovery asks for its language before setup can continue, setup answers it in English by itself; leave English selected. If setup still stops at 42 % with "WSM couldn't take control of the macOS installer", report it with `logs/provision.log` and `cache/tmp/prov_screen.ppm` (zipped) from the WSM folder: the picture shows what Recovery was waiting for.

### Setup stays at 58–63 %

macOS can restart into Recovery in the middle of the installation. Setup notices that after about 2 minutes and starts the installation again on the same disk, without downloading macOS again. If it ends in Recovery three times, setup stops with a message; report it with `logs/provision.log` and `logs/last-installer-screen.ppm` (zipped) from the WSM folder.

### App windows stay black on AMD integrated graphics

Ryzen integrated GPUs often get only 512 MB of dedicated memory, and the driver resets the GPU when macOS composites its first windows. WSM switches to compatible graphics after that happens twice. To keep GPU acceleration, raise the integrated GPU's memory in BIOS/UEFI (often **UMA Frame Buffer Size**, under AMD CBS > NBIO > GFX Configuration) to 2–4 GB, then select GPU acceleration again in Settings > Graphics.

### Setup can't reach Apple or GitHub

Setup downloads macOS from Apple (`swscan.apple.com`) and OpenCore from GitHub. On networks that block them, connect through a VPN, or select **Use an installer I already have…** in setup and pick a `macOS-…-offline-installer.img` that WSM downloaded before (on this or another PC).

### Can I run other macOS versions?

WSM installs macOS Tahoe (26). **macOS 27** is experimental: on a working Tahoe runtime with GPU acceleration, **Settings > macOS 27 > Build macOS 27** builds it next to 26 with [Liberator](https://github.com/nullmoth/liberator) (nullmoth, PolyForm Noncommercial 1.0.0; WSM downloads it from its official release and checks it). It needs about **100 GB free**, and building and installing it can take **several hours**, substantially longer than the ordinary Tahoe setup. Start it when the PC is not needed for demanding work so the CPU and storage load does not interrupt your work; leave the PC powered on and connected to the internet. Settings shows the build progress, and the process resumes from its saved stage after WSM closes or Windows restarts. After completion, macOS 27 starts by default. **Remove macOS 26** can then reclaim Tahoe's space; Recovery is retained for repairs. This experimental workflow has been fully tested on one NVIDIA-equipped PC.

## Roadmap

1. **Validate what is merged.** Run the remaining Experimental items on a Windows PC with a Mac guest, in the order in
   [windows-integration-roadmap.md](docs/windows-integration-roadmap.md#suggested-order): `wsm.toml` and the app
   library, then the guest payload, then the WSM bus and devices on a disposable VM.
2. **Install-test and sign the installer.**
3. **Updates:** give this repository its own update channel.
4. **Simulator smoothness:** reach a steady 60 fps when scrolling.
5. **Next integration work:** files on the clipboard, per-app jump lists.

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
      Kext["WsmBus / WsmFs kexts"]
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
  Ssh -- "~/Windows" --> Dav
  Fs -- "SFTP" --> Ssh
```

The daemon `wsmd` owns the VM. It talks to macOS over SSH with a per-PC key, reads each Mac window through the
`wsm_winshot` helper, and hands frames to the compositor, which draws every Mac window as its own Windows window.
Input goes back through QEMU. Newer channels use shared memory instead of the network: the WSM bus for devices and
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

**Does it work with an AMD card?** Yes on the tested Radeon RX 5700: macOS reports Metal 3 and draws the desktop,
apps and the iOS Simulator. Other AMD cards are not tested. [docs/amd-gpu.md](docs/amd-gpu.md) has the details.

More questions: [docs/faq.md](docs/faq.md). Problems: [docs/troubleshooting.md](docs/troubleshooting.md).

## Having issues?

1. Run `wsm doctor`, and export diagnostics from **Manager > Settings > General**.
2. Look through [troubleshooting](docs/troubleshooting.md) and the [FAQ](docs/faq.md).
3. Send the report as [SUPPORT.md](SUPPORT.md) describes.

What you need:

- Visual Studio 2022 or later (or its Build Tools) with **Desktop development with C++** (MSVC v143 or later and a Windows 10/11 SDK);
- CMake 3.25 or later;
- the Microsoft.Web.WebView2 NuGet package, at the version `.github/workflows/ci.yml` pins, extracted into `third_party/webview2`.

```powershell
cmake -S . -B build/native -G "Visual Studio 17 2022" -A x64
cmake --build build/native --config Release --parallel
ctest --test-dir build/native -C Release --output-on-failure -E wsm_runtime_storage_tests
```

The tests use `%TEMP%`, so they run from any folder and drive. `wsm_runtime_storage_tests` makes junctions on other drives and is left out above. `scripts/build-reims-vgpu.ps1` builds the GPU runtime in `<WSM folder>\upstream\reims-vgpu` with the portable MSYS2 toolchain in `<WSM folder>\toolchains\msys64`; it takes the WSM folder from its own location, or from `%WSM_ROOT%`.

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
