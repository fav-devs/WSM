# Getting started

From a Windows PC to a Mac app in a Windows window. Setup takes about an hour, most of it the macOS download and
installation, and you only do it once.

## 1. Check the PC

| | Needed | Notes |
|---|---|---|
| Windows | Windows 11, or Windows 10 21H2 or newer, x64 | Windows 11 on ARM64 installs the same build, but macOS then runs in software emulation (TCG) and is several times slower. |
| CPU virtualization | On in the firmware | Intel: "Intel Virtualization Technology" / "VT-x". AMD: "SVM Mode" / "AMD-V", often off by default. |
| Windows features | **Windows Hypervisor Platform** and **Virtual Machine Platform** | Turn them on in *Turn Windows features on or off*, then restart. |
| Graphics | A GPU whose driver supports Vulkan | NVIDIA is the tested path. AMD Radeon does not work yet ([amd-gpu.md](amd-gpu.md)). "Microsoft Basic Display Adapter" is not enough: install the vendor's driver. |
| Memory | 6 GB minimum | 8 GB or more for Xcode; 16 GB for the iOS Simulator, with 8 GB or more given to the Mac. |
| Disk | About 60 GB free, on an SSD | The installer image is 13-20 GB; the Mac's disk is about 20 GB after setup and grows with apps. Setup warns before using a slow drive. |
| Network | Internet during setup | macOS is downloaded from Apple. WSM does not include macOS. |
| OpenSSH client | Windows' optional feature | Normally installed. If not: *Settings > System > Optional features > OpenSSH Client*. |

The setup wizard checks all of this and tells you what is missing, in plain words.

## 2. Install WSM

**With an installer.** Run `WSM-Setup-<version>.exe`. It installs for your account only (no administrator rights),
by default into `%LOCALAPPDATA%\Programs\WSM`. Releases of this repository will be listed under
[Releases](https://github.com/fav-devs/WSM/releases); until one is published, build the installer from source.

**From source.** On a Windows PC with Visual Studio 2022 (C++ desktop workload), CMake, the .NET 9 SDK and
PowerShell 7, follow [CONTRIBUTING.md](../CONTRIBUTING.md#building). The short version:

```powershell
cmake -S . -B build\native -G "Visual Studio 17 2022" -A x64
cmake --build build\native --config Release --parallel
pwsh packaging\build-release.ps1 -Version 0.3.0 -BinDir build\native\bin\Release
```

`build-release.ps1` stages `dist\WSM-<version>-win64\`. It also needs the prepared runtime pieces (QEMU with
reims-vgpu, `reims-ctl`, firmware) that the release process provides. Compile `packaging\wsm-setup.iss` with Inno
Setup 6 to get the installer.

## 3. First run

1. Open **WSM** from the Start menu. The Manager opens on the setup wizard.
2. **Resources.** Choose how many CPU cores and how much memory the Mac gets. The wizard suggests values for
   your PC. You can change them later (the Mac uses them from its next start).
3. **Apple's license.** Read and accept it. macOS is not installed without it.
4. **Download and install.** WSM downloads macOS from Apple, installs it, and sets up the runtime account. If the
   PC restarts or the download stops, open WSM again: setup continues, and downloaded files are kept.
5. When the Manager shows the **Apps** page, the Mac is ready.

Expect 40-60 minutes on an SSD with hardware acceleration. A hard disk or Windows on ARM64 takes much longer.

## 4. Open a Mac app

- **Manager > Apps**: click an app. *System Apps* holds Finder, System Settings, Terminal and the other built-in apps.
- **Start > Mac Apps**: every installed Mac app has a shortcut there; pin it to Start or the taskbar like any app.
- **Quick launcher**: press **Ctrl+Alt+Space**, type part of the name, press Enter.

The first app after a full shutdown waits for macOS to boot. After that, apps open in seconds. When no Mac window
has been open for a few minutes, WSM pauses the Mac; it resumes when you open an app.

### Install more apps

- **Install app** on the Apps page, or drop a file on it.
- In Explorer, right-click a `.dmg`, `.pkg` or `.app` and choose **Add to WSM**. WSM shows what the file holds
  before installing it.
- The Mac App Store and Homebrew work inside the Mac. Sign in to the App Store yourself if you want it; WSM
  never signs in for you.
- Updates: [app-library.md](app-library.md) explains the update sources, schedules and rollback.

## 5. Use the whole Mac

**Desktop mode** shows the full macOS desktop (menu bar, Dock, Finder) in one window or full screen:

- Press **Ctrl+Alt+M**, click **Open Mac desktop** in the Manager, choose **Mac Desktop** in the tray menu, or run
  `wsm desktop` (`wsm desktop --windowed` for a window).
- Full screen, the Windows key and Alt+Tab go to the Mac. Press **Ctrl+Alt+Win** to release the keyboard.
- Press **Ctrl+Alt+M** again to go back to separate app windows.

**Full session** signs in to a separate macOS account, full screen, from **Start > macOS (full session)** or
`wsm session start`. Use it when you want a Mac of your own rather than apps on Windows. Details:
[full-session.md](full-session.md).

## 6. Files

- **Windows files in the Mac:** `~/Windows/C`, `~/Windows/D`, ... in Finder.
- **Mac files in Windows:** **WSM Mac** in Explorer's navigation pane (your Mac home folder,
  [mac-files.md](mac-files.md)).
- **Drag and drop:** drop files on a Mac window to open them there.

## 7. Make it yours

- **Manager > Settings > General**: start with Windows, Mac app size, updates, runtime password, diagnostics.
- **Keyboard shortcuts**: [hotkeys.md](hotkeys.md).
- **Configuration as a file**: `wsm config export` writes your current setup as `wsm.toml`; edit it and run
  `wsm config diff`, then `wsm config apply` ([wsmfile.md](wsmfile.md)).
- **Memory**: macOS keeps what it uses plus some room to spare and gives the rest back to Windows. This is on by
  default and sets itself up after macOS's first start. Manager > Resources > Memory shows how much came back, and has a ceiling,
  an off switch and Check now; `wsm memory status` shows the same in a terminal ([adaptive-memory.md](adaptive-memory.md)).
  On the real Mac, QEMU's working set fell from 8.5 GB to 4.0 GB within about 2 minutes of idling.
- **Restore points** before big changes: Manager > Mac > Snapshots, or `wsm snapshot create --name "before update"` while
  the Mac is shut down ([snapshots.md](snapshots.md)).

## Update and uninstall

- **Update:** quit WSM from the tray, run the new installer over the same installation. Your Mac, apps and settings
  are kept; macOS is not downloaded again.
- **Uninstall:** shut the Mac down, then *Settings > Apps > Installed apps > WSM > Uninstall*. The uninstaller removes
  the files it installed. The Mac's disk and settings under `runtime\` were created later and stay in the install
  folder until you delete it, which frees about 20 GB or more. Export a backup first if you want to keep the Mac
  ([snapshots.md](snapshots.md#export-and-import-backups-outside-the-pc)).

Something wrong? [troubleshooting.md](troubleshooting.md).
