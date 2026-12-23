# Troubleshooting

Find the message you see, then follow the fix. The messages below are quoted from WSM's source, so they match what
the Manager, the setup wizard or `wsm.exe` show. If nothing here helps, save a diagnostic report (below) and open
an issue ([SUPPORT.md](../SUPPORT.md)).

## Collect diagnostics first

- **Manager > Settings > General > Diagnostics > Save logs**: writes a report and shows where it was saved. In the setup wizard
  the button is **Save diagnostic report**. Messages that say "Save a diagnostic report" mean this button.
- **Bug report details** (same section) copies versions and state to the clipboard.
- Logs are in `<WSM folder>\logs\`. Start with `wsm.log` (what WSM runs on, then what went wrong). Details: `provision.log` (setup), `runtime.log`, `window-stream.log` (app windows,
  Desktop mode). Setup screenshots of a failed step are `.ppm` files in `logs\` or `cache\tmp\`.
- Review files before you share them. Never post passwords, tokens, private SSH keys or Apple Account details.

## Setup

| Message | What to do |
|---|---|
| Windows Hypervisor Platform is turned off. Turn on "Windows Hypervisor Platform" and "Virtual Machine Platform" in Windows Features ... | Do exactly that (*Turn Windows features on or off*), then restart Windows. |
| Windows Hypervisor Platform is installed, but the Windows hypervisor isn't running. Turn on CPU virtualization in BIOS/UEFI ... | Turn on SVM/AMD-V or VT-x in the firmware. If it is already on, run `bcdedit /set hypervisorlaunchtype auto` in an administrator Command Prompt and restart. |
| Windows Hypervisor Platform is on, but Windows refused to create a virtual machine (...) | Restart Windows, install Windows updates, and update or close other virtualization software (older VirtualBox or VMware, Android emulators). |
| This PC's graphics driver has no Vulkan support, which WSM's macOS graphics need. | Install the current driver from Intel, AMD or NVIDIA (not "Microsoft Basic Display Adapter") and restart. |
| The selected drive needs about 59.7 GB of free space. | Free space, or choose another drive for the runtime in the wizard. |
| Choose a folder on a local drive, rather than a drive root or network share. / WSM could not use this folder. Choose a writable local folder on another drive. | The runtime folder must be a writable folder on a local drive. Existing runtime files are kept. |
| Windows does not have enough available committed memory to start macOS (N MiB needed, plus overhead). | Close other apps, or turn on a system-managed Windows paging file, then retry. Downloaded files are kept. |
| Windows' OpenSSH client (ssh-keygen) isn't available. / The OpenSSH client is missing on Windows | Install *OpenSSH Client* in *Settings > System > Optional features*. |
| WSM couldn't protect its private SSH key. | The WSM folder is on a drive that cannot hold file permissions. Install WSM on an NTFS drive. |
| Apple's license must be accepted before macOS can be installed. | Accept the license in the wizard. |
| WSM couldn't reach GitHub. Check the internet connection. | Only the update check failed; setup and the Mac keep working. |
| WSM's setup files are missing. Reinstall WSM. / WSM's runtime components are missing. Reinstall WSM. | Run the installer again over the same folder. Your runtime disk is kept. |
| Setup stops at a percentage for a long time | The download has several steps, each with its own percentage ("Current download step: N%"). On a hard disk or ARM64, steps take much longer. If nothing moves for an hour, save a diagnostic report. |
| WSM couldn't start macOS's recovery system to finish the setup. / ... Save a diagnostic report. | Close WSM, open it again: setup resumes. If it fails the same way, save a report and attach `provision.log` and the latest `.ppm`. |

## Starting the Mac and opening apps

| Symptom or message | What to do |
|---|---|
| The macOS runtime didn't start. / The runtime didn't answer. | Wait a minute and try again; the first start after a Windows restart is slow. Then Manager > Settings > General > **Repair the runtime** (shared files are kept). |
| The macOS runtime is not responding. Start it, then try again. | Start it from the Manager or the tray, then retry the action. |
| The macOS runtime remains paused. Save a diagnostic report in Settings. | Save logs and report it. Resume from the tray first. |
| `WSM is not running (wsmd does not answer on 127.0.0.1:17421)` from `wsm.exe` | Open WSM from the Start menu (it starts the daemon). If it still fails, another program may hold port 17421: `netstat -ano | findstr 17421`. |
| QEMU fails to start, or WSM talks to the wrong SSH server | Something else used port 2222. WSM now moves the Mac's SSH port to a free one before starting; if you run an old build, stop the other program (Docker, WSL port proxy, another VM). |
| macOS restarted by itself, a long build stopped, or the Mac is slow | `wsm status` shows the guest watchdog's `Mac:` line; in the Mac, `wsmg watchdog status` and `wsmg watchdog history` name the panic, crash, crash loop or busy process, with a fix ([guest-watchdog.md](guest-watchdog.md)). A kernel panic in `pmap_page_protect` with `bluetoothd`: `sudo launchctl disable system/com.apple.bluetoothd`, then restart macOS. |
| A Mac app opens but its window is black or the wrong size | Resize or maximize it once; see [window-resize.md](window-resize.md). Check `logs\window-stream.log` for `winshot:` lines. |
| Typing non-ASCII characters does nothing | The capture helper needs the Accessibility grant in the Mac ([unattended-grants.md](unattended-grants.md)). Without it, only ASCII is typed. |
| A shortcut does nothing; the Manager says `another program already uses <chord>` | Pick another chord in Manager > Settings > General > Keyboard shortcuts ([hotkeys.md](hotkeys.md)). |
| Ctrl+Alt+M opens Desktop mode on a layout where Ctrl+Alt is AltGr | Change the Desktop hotkey ([desktop-mode.md](desktop-mode.md)). |
| Browsing `~/Windows` in the Mac takes very long after restarting WSM | An older QEMU process kept the share's port. Restart macOS once. `netstat -ano | findstr 17422` must show only `wsmd.exe` ([resource-profiles.md](resource-profiles.md)). |

## Apps and updates

| Message | What to do |
|---|---|
| installing a package needs passwordless sudo for the Mac user | The runtime account was not provisioned with passwordless sudo. Repair the runtime, or update the WSM tools in macOS from Manager > Settings > General > **WSM tools in macOS**. |
| The downloaded update didn't match its published checksum. / The downloaded update is incomplete. | The download was damaged. Try again later; nothing was installed. |
| Wait until setup or the app installation has finished. | Another install is running; wait for it. |
| Not a valid .app bundle (missing Contents/Info.plist) | The file is not a Mac app. Use the `.dmg` or `.pkg` the vendor provides. |
| An app update fails or breaks the app | Roll back from the app's menu on the Apps page ([app-library.md](app-library.md)). |

## Configuration (`wsm.toml`)

`wsm config validate` prints `file:line:column` for every problem, with a suggestion for misspelled keys
(`vm.cpu: unknown key; did you mean 'vm.cpus'?`). A key that looks like a secret is always an error: keep
passwords out of the file. `wsm config rollback` undoes the last apply ([wsmfile.md](wsmfile.md)).

## Snapshots and backups

| Message | What to do |
|---|---|
| Shut the Mac down first: restore points and clones are made while it is off. | Shut down from the Manager, then retry. The Manager offers to do it for you. |
| Another restore point operation is still running. / WSM is finishing a restore point operation; try again in a moment. | Wait; an interrupted operation is completed or rolled back automatically. |
| Delete the restore points first: freeing up space rewrites the disk and would discard them. | *Free up space* compacts the disk, which drops internal snapshots. Export what you need, delete the points, then compact. |
| Choose a folder outside WSM's own folder, such as a USB drive or a network share. | Exports must go outside the WSM folder. |
| The backup is incomplete: / The backup is damaged: | The export did not finish (no `manifest.json`) or a checksum failed. Run the export again; it resumes. |
| Set up the Mac on this PC first; importing borrows its configuration. | Import needs a working Mac on this PC ([snapshots.md](snapshots.md)). |

## Network

| Symptom or message | What to do |
|---|---|
| Use HOSTPORT:MACPORT, for example 8080:80 (add 'lan:' in front to open it to your network, or 'udp/' for UDP). | Fix the forward's format. |
| Couldn't open that port on this PC. Another program may be using it. | Choose another host port. |
| The Mac has no LAN address in bridged mode | Is Npcap installed and the adapter connected? Run `wsm net status`. On Wi-Fi, check the router for client isolation ([networking.md](networking.md#troubleshooting)). |
| Other devices cannot reach the Mac | Expected in NAT mode. Add a `lan:` forward and allow QEMU in Windows Firewall. |
| Test what works | `wsm net test` (or **Test connection**) checks the router, DNS and HTTPS from inside the Mac. |

## Full session

| Symptom or message | What to do |
|---|---|
| Stuck at the macOS login window | `wsm session stop`. If that does not help: Shut down macOS from the status chip in the Manager's title bar, then start again; the runtime account signs in at boot ([full-session.md](full-session.md#install--test-needs-the-owner)). |
| Stop the full session before changing its account. | Stop it first (tray, or `wsm session stop`). |
| No full-session password is saved on this PC. | Set the account up again from the Manager's full-session card. |

## GPU

| Symptom | What to do |
|---|---|
| Black Mac screen on an AMD Radeon; logs show `ERROR_DEVICE_LOST` / "GPU fault" | Seen with older builds; the RX 5700 now works. If it happens, set Manager > Settings > General > **Graphics card for macOS** back to Auto or the NVIDIA card or remove `MESA_VK_DEVICE_SELECT` from `vm.toml` ([amd-gpu.md](amd-gpu.md)). |
| Use Auto or a vendor:device id such as 10de:2503. | The GPU setting takes `Auto` or a PCI id. |
