# WSM 0.2.7

WSM 0.2.7 adds an experimental macOS 27 build workflow, automatic iPhone and iPad connections, and fixes for setup, AMD graphics, Windows on ARM64 and taskbar shortcuts.

Run **WSM-Setup-0.2.7.exe** to update an existing installation in place. Your macOS runtime, Mac apps and settings are preserved. Save your Mac documents and fully quit WSM from the system tray before updating.

## macOS 27 — experimental

On a working Tahoe runtime with GPU acceleration, open **Settings > macOS 27 > Build macOS 27**. WSM builds macOS 27 alongside macOS Tahoe using [Liberator](https://github.com/nullmoth/liberator) by nullmoth, distributed under PolyForm Noncommercial 1.0.0. The required Liberator downloads come from its official release and are verified against pinned SHA-256 hashes.

**Allow several hours for this process.** Building and installing macOS 27 takes substantially longer than the ordinary Tahoe setup and can place a sustained load on the CPU and storage. Start it when you do not need the PC for demanding work, leave it powered on and connected to the internet, and allow it to finish in the background. The 40–60-minute SSD estimate for the initial Tahoe setup does not apply to macOS 27.

- One action starts roughly 14 stages, including preparation, kernel collection building, installation, configuration, first boot and tuning. Progress is shown in Settings.
- Progress is saved: after WSM closes or Windows restarts, the build resumes from its saved stage.
- WSM keeps the runtime awake and postpones compaction and WSM updates while the build is active.
- After completion, macOS 27 boots by default without a boot picker. Automatic sign-in, SSH, iMessage and FaceTime are retained, with Metal GPU acceleration enabled.
- Each start of macOS 27 includes a slower first sign-in: about 9 minutes on an SSD and up to about 30 on a hard disk. WSM waits for it instead of restarting macOS, and Mac apps become available once the desktop is up. **Settings > Runtime** shows the running version, such as **macOS 27.2**.
- Once you have checked macOS 27, **Remove macOS 26** can reclaim Tahoe's space. Recovery is retained for repairs.

**Requirements:** a working macOS Tahoe runtime with GPU acceleration and about **100 GB of free space**. This workflow is experimental and has been fully tested on one NVIDIA-equipped PC; results on other hardware may differ.

## iPhone and iPad over USB

iPhones and iPads now connect automatically to macOS while the runtime is running, making them available to Finder, Xcode and other Mac apps.

- Keep the connection through **Trust This Computer** pairing and device reconnects, fixing the previous disconnect immediately after pairing.
- See attached devices in **Settings > USB devices**.
- Select **Disconnect** to return a device to Windows and keep it there until it is unplugged.
- Get an explanation when attachment fails, including when iTunes, Apple Devices or 3uTools on Windows is holding the device.

USB forwarding requires UsbDk. A device attached to macOS is unavailable to Windows until released.

## Setup and everyday settings

- **Reuse an existing installer (#191):** choose **Use an installer I already have…** and select an offline macOS installer image previously downloaded by WSM, including one copied from another PC. This avoids downloading roughly 19 GB again.
- **Network errors (#196, #181):** clearer explanations and suggested actions when Apple or GitHub cannot be reached.
- **Start menu organization (#183):** optionally place Mac app shortcuts inside a **WSM Apps** folder.
- **Persistent display size (#165, #188):** choose the Mac screen size in Settings and retain it after restarting.

## Fixes

### Setup stopping at 42% or 1%

- Find the installer package again after **No-copy installer refused**, allowing the copy fallback to continue (#151).
- Retype garbled Recovery commands at a slower rate instead of waiting for a timeout (#170).
- Use compatible graphics for GPUs with Vulkan older than 1.3, such as the GT 730, including runtimes created by an older WSM (#199, #212).
- Fix hybrid AMD/NVIDIA laptops incorrectly failing the Vulkan check at 1% (#205).

### AMD graphics and Windows on ARM64

- Fix Radeon device loss that left Mac app windows black (#172, #218).
- Automatically switch to compatible graphics after repeated GPU resets. GPU acceleration can be selected again under **Settings > Graphics** (#147, #184).
- Document the Ryzen integrated-GPU BIOS setting: increasing the **UMA Frame Buffer Size** to 2–4 GB can help retain GPU acceleration.
- Fix Windows-on-ARM64 startup failing with **0xc000007b** (#201).

### Taskbar, input and reliability

- Fix pinned Mac app shortcuts opening a console with **Failed to bind 127.0.0.1:17421**. Every Mac window now pins correctly, and older pins open WSM (#202).
- Restore changing the runtime password from Settings (#198).
- Follow the Windows scrolling direction (#173).
- Avoid crashing at startup when a configured storage location has disappeared (#148).
- Stop the **Add app** tile replaying its animation every 2.5 seconds (#203).

## More complete uninstall

The uninstaller now also removes WSM and Mac app taskbar pins, the runtime SSH key copy in **%LOCALAPPDATA%\WSM**, WSM's temporary streamed frame, update downloads and diagnostic reports, logs and the manager's browser cache (#85, #186).

**It still asks before deleting macOS and your Mac apps.** The README describes what is removed.

## Known limits

- WSM remains in active development and is not fully stable. Hardware, app compatibility and performance can vary.
- macOS 27 is experimental, requires GPU acceleration and has been fully tested on one NVIDIA-equipped PC.
- AMD and Windows-on-ARM support have not been confirmed on every model. Windows on ARM runs the x86-64 guest through slower software CPU emulation.
- iPhone/iPad forwarding needs UsbDk and requires Windows applications to release the device.
- WSM is not code-signed yet, so Windows SmartScreen may show a warning. Download release files only from this official repository.

If a problem remains, search existing reports before opening a new one. Include a WSM diagnostic report; setup failures are much easier to investigate with **provision.log** and a matching PPM screen. Thank you to the Discord testers and everyone who supplied reproducible reports and helped verify the fixes.

## Downloads

| File | Description |
| --- | --- |
| WSM-Setup-0.2.7.exe | Standard installer; recommended for installation and updates |
| WSM-0.2.7-win64.zip | The packaged program files without the installer |
| WSM-0.2.7-source.zip | Public source matching the v0.2.7 tag |
| SHA256SUMS-0.2.7.txt | SHA-256 checksums for the installer, portable ZIP and source ZIP |

The same installer supports x64 and Windows-on-ARM64 hosts. The win64 ZIP contains x64 program files; Windows on ARM uses Windows' x64 emulation.

The supplied installer and portable ZIP have been checked against their SHA-256 checksums. The existing December 10 build log records all 11 test suites passing; automated tests do not replace real hardware and application testing.
