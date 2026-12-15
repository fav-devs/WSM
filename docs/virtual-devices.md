# Virtual devices: Windows keeps the hardware, the Mac gets native-feeling devices

Status: **implemented, tested on Linux only.** Nothing here has run on a Mac or on Windows yet. No Mac and no Windows
machine were available, and the owner's Mac must not be touched. The pure parts (rings, protocol, resampler, drift
control, camera formats, HID descriptors, input policy, the USB state machine, settings and the Wsmfile section) have
unit tests that run on Linux. The Windows code compiles with mingw `-Werror` (the WinRT Bluetooth backend against a
C++/WinRT projection generated from the Windows SDK metadata, see [Bluetooth](#bluetooth-a-shared-virtual-controller)). The macOS code passes a syntax check
against the macOS 15.5 SDK headers (`tests/bus/macos-sdk-check.sh`). Everything is **off by default**.

Until now WSM could only give a Mac a physical USB device by taking it away from Windows (driver swap, one OS at a
time). The model here is different. Windows keeps its devices and its drivers, and the Mac gets *virtual* devices
that are fed over the [WSM bus](wsm-bus.md) (a shared-memory channel, the same mechanics as native storage) or, for
the webcam, over a virtual USB device in QEMU.

| Device | What macOS sees | How | Mac software | Default |
|---|---|---|---|---|
| Speakers | "WSM Speakers" output | bus AUDIO_OUT → WASAPI render | WSM Audio HAL plug-in (user space, no kext) | off |
| Microphone | "WSM Microphone" input | WASAPI capture → bus AUDIO_IN | same plug-in | off |
| Webcam (default route) | a USB webcam ("WSM Camera") | QEMU `wsm-uvc` USB device ← Media Foundation | **none** (macOS's own UVC driver) | off |
| Webcam (alternative) | a CoreMediaIO camera | bus CAMERA ← Media Foundation | WSM Camera.app + CMIO extension (needs signing or SIP off) | off |
| Keyboards, mice, controllers | native HID devices | Raw Input / XInput → bus HID → `WsmBusHIDDevice` | WsmBus.kext (OpenCore-injected, like WsmFs) | off |
| Bluetooth (LE) | a USB Bluetooth controller (BCM20702 identity) | QEMU `wsm-bt` USB device ↔ HCI controller emulated in wsmd ↔ WinRT `Windows.Devices.Bluetooth` | none (macOS's own Bluetooth stack); maybe BlueToolFixup, see below | off |
| A spare USB device (Bluetooth dongle...) | the real device | dedicated flow: `usb-host` via UsbDk, with guard rails | none | per device |
| Wi-Fi | nothing (cosmetic status only) | bus STATUS JSON | no consumer yet | off |
| Window pictures (window mode) | nothing new: the same windows, without the ssh tunnel | bus WINDOW ← `wsm-winbus` ← `wsm_winshot` ([window-bus.md](window-bus.md)) | `wsm-winbus` LaunchAgent (`wsmg agents enable winbus`) | announced when the bus is up; used when the agent runs |

Settings: the Manager's **Devices** page, `wsm.toml` [`[devices]`](wsmfile.md#devices), or
`GET/POST /api/settings/devices` (stored in `runtime\config\devices.json`). Audio, camera and Wi-Fi status apply at
the next macOS start, because they are QEMU devices added at cold boot. Input rules and USB choices apply at once.
wsmd adds `-device wsm-bus-pci` / `-device wsm-uvc` / `-device wsm-bt` only when the installed QEMU lists them (`-device help`), so a
stock QEMU still boots, and the skipped device is logged in `logs\runtime.log`.

## Audio

Replaces the microphone gap in [audio.md](audio.md). With virtio-sound, macOS has no in-box driver
([camera-mic.md](camera-mic.md)), and a `streams=1` card is output-only anyway.

- **Mac side**: `src/wsm-guest-agent/audio/wsm_audio_plugin.c`, an AudioServerPlugIn (the HAL plug-in API that
  Apple's NullAudio sample uses). It runs in coreaudiod's sandboxed helper. **No kext, no entitlement and no
  approval prompt are needed.** `/Library/Audio/Plug-Ins/HAL` is outside SIP.
  - Two devices at 48 kHz float32: speakers (stereo) and microphone (mono), each with volume and mute.
  - The IO thread only copies between CoreAudio and the channel's ring (`wsm_audio_link.c`): lock free, no system
    calls.
  - A worker thread opens a channel when a device starts IO and closes it when IO stops. Windows therefore opens the
    real microphone, and lights its privacy indicator, only while a Mac app records.
  - `Info.plist` lists the WsmBus user client under `AudioServerPlugIn_IOKitUserClients`, so the sandbox lets the
    helper open it.
- **Windows side**: `src/wsm-runtime/src/devices/wasapi_audio.cpp` (shared-mode WASAPI, event driven, a 10 ms host
  period) behind pure bridges:
  - `bridge.hpp`, with tests in `wsm_audio_dsp_tests`.
  - `resampler.hpp`: windowed-sinc, any rate to any rate, with a continuously adjustable ratio.
  - `drift.hpp`: a PI controller on the buffer fill level that steers the resampler by ppm, plus a one-time resync
    when the level is far off.
  - `sample_fifo.hpp`.
- **Clocks.** The Mac device runs on the Mac's clock and WASAPI on the sound card's. The host absorbs the difference;
  the plug-in never resamples.
- **Latency.** Target buffer: max(2 Mac periods, 1024 frames), about 21 ms at 48 kHz. It never grows: a full ring
  drops (counted) and an empty one plays silence, then re-buffers.
- **Volume and mute.** The speakers' volume and mute *are* the Windows "Mac (WSM)" session volume, synced both ways.
  The microphone's volume is applied on the Mac, and its mute is also sent to Windows.
- **Permissions.**
  - Windows: "Let desktop apps access your microphone" must be on. wsmd checks it before opening a capture channel,
    and the Manager shows "Microphone blocked by Windows".
  - macOS: each recording app asks for Microphone permission once (TCC; this cannot be pre-granted with SIP on).
- **Device choice.** `audio.output` / `audio.input` are Windows friendly names. A name that is not found falls back
  to the default device. `input = "off"` gives speakers only.
- Coexists with the virtio-sound microphone (`vm.audio_input`); the Wsmfile warns that the Mac would then have two.

## Camera

**Research result for macOS 26 in a VM booted by OpenCore with SIP on:**

- A **CoreMediaIO camera extension is a system extension.** macOS activates one only if it is signed by a Developer ID
  team, with the `com.apple.developer.system-extension.install` entitlement and notarization, or if the Mac is in
  system-extension developer mode (`systemextensionsctl developer on`), which **requires SIP off**. The WSM Dev
  Signing identity is self-signed, so the extension **does not load in the default WSM VM.** OpenCore cannot inject a
  system extension; it only injects kexts.
- **DAL plug-ins** (the old route) were deprecated in macOS 12.3 and are not loaded by current camera clients. They
  were not used.
- An "AVFoundation capture plug-in" does not exist as a public extension point.
- **What works without any of that: a USB webcam.** macOS has an in-box UVC driver (UVCAssistant). So the default
  route is a **virtual UVC camera inside QEMU** (`packaging/qemu/wsm-uvc/wsm-uvc.c`, a USB 2.0 high-speed device,
  1234:5755, on the existing `xhci.0`). Nothing has to be installed on the Mac.

Default route, `camera.mode = "uvc"`:

- wsmd (`UvcFeeder` in `mf_camera.cpp`) captures the chosen Windows webcam with Media Foundation and writes frames
  into a seqlocked mailbox `Local\WSM.Uvc.<vm>.shm`
  ([`wsm_uvc_mailbox.h`](../src/wsm-runtime/include/wsm/devices/camera/wsm_uvc_mailbox.h)).
- The QEMU device packetizes the newest frame for macOS. The camera format list is decided before QEMU starts
  (`uvc_offer()` in `uvc_feed.hpp`). Formats:
  - **MJPEG** is passed through untouched (most webcams).
  - **YUY2** is offered only where it fits the USB bandwidth.
  - The fastest rate is kept per size; at most 16 formats.
- **USB budget.** High-speed isochronous is 3 × 1024 bytes per microframe (24.5 MB/s). `transfer = "bulk"` allows
  about 40 MB/s, but macOS's UVC driver expects iso; bulk is the fallback if iso stutters.
- The Windows camera is opened only while a Mac app streams (the device tells wsmd through `want_format`), and is
  released when the app stops.
- Windows apps cannot use the camera while the Mac does (Media Foundation exclusive access). The Manager says so.

Alternative route, `camera.mode = "extension"`:

- `src/wsm-guest-agent/camera/extension/` holds WSM Camera.app: an activator plus a CMIO extension.
- Frames arrive over a bus CAMERA channel (MJPEG passthrough or NV12/YUY2; fragments reassembled by
  `wsm_cam_reasm.c`).
- Keep it for a future paid Developer ID, or for a SIP-off development VM. The Manager asks for confirmation before
  selecting it.

Windows privacy: "Let desktop apps access your camera" must be on (checked; the Manager shows "Blocked by Windows").
macOS asks each app for Camera permission once.

## Input devices

Route chosen: **the kext**. `IOHIDUserDevice` from user space needs the restricted
`com.apple.developer.hid.virtual.device` entitlement, which a self-signed binary cannot carry with SIP on.

- WsmBus.kext already loads with SIP on through OpenCore. It publishes one `IOHIDDevice` (`WsmBusHIDDevice`) per bus
  HID channel.
- IOHIDFamily turns that into a normal keyboard, mouse or game controller, and keystrokes never pass through a user
  process.
- **Windows side** (`raw_input.cpp`):
  - Raw Input with `RIDEV_INPUTSINK` for keyboards and mice. Injected input is ignored, so the VM window's own
    synthesized keys are not looped back.
  - XInput polled at 250 Hz for Xbox-style controllers.
  - The kext receives **synthesized, standard descriptors** (boot keyboard, 5-button mouse with wheel and pan,
    a gamepad with 11 buttons, a hat, two sticks, two triggers and a rumble output report) rather than each device's
    own descriptor. That keeps parsing on the Mac trivial and safe.
  - Raw descriptors are validated on the host (`hid.hpp: parse_report_descriptor`) before anything is announced.
- **Sharing policy** (`policy.hpp`, `[devices.input]` rules, first match wins):
  - controllers are sent **while a WSM window is in front**;
  - keyboards and mice are **off**.
  - Reason: the WSM window already types into and moves the Mac. Sending them too would type twice.
  - Windows never loses a device. Hiding input from Windows would need a filter driver, which is out of scope.
- **Focus.** On focus loss, held keys are released so nothing sticks. Rumble from macOS goes back to XInput.
- **Caveats to verify on the Mac:**
  - Game Controller framework support for a generic HID pad varies by game. Apps that use IOHID directly always see
    it.
  - Whether the horizontal-scroll (AC Pan) sign matches Windows is listed in the test plan.

## USB and Bluetooth

There is **no raw HCI passthrough**: a physical radio belongs to Windows or to the Mac, never both. Windows keeps its
radio and the Mac gets an *emulated* one, see [Bluetooth](#bluetooth-a-shared-virtual-controller). The flow below is
only for a spare device given to the Mac for good.

### Dedicated device flow

`src/wsm-runtime/include/wsm/devices/usb/dedicated.hpp` (pure, tested in `wsm_usb_dedicated_tests`) adds a clean
state machine and API on top of QEMU's `usb-host`.

- **States:** `windows` → `detaching` → `mac` → `returning` → `windows`. When macOS stops, every device goes back
  automatically.
- **Guard rails**, three levels:
  - **Refuse**:
    - no UsbDk (QEMU cannot take a device from Windows without replacing its driver);
    - hubs;
    - the disk that holds WSM itself.
  - **Confirm** (only with an explicit "give it anyway"):
    - the PC's *only* keyboard or *only* mouse;
    - the default audio device;
    - storage.
  - **Info**:
    - cameras;
    - Bluetooth radios (macOS drives only Broadcom chips natively; others show up but do nothing);
    - input devices that are also shared.
- **Remembered choices** per device (`vvvv:pppp/serial`, or `@port` when there is no serial): `ask`, `mac` (given
  automatically at each macOS start, but never past a Confirm warning) or `windows`. Stored in
  `runtime\config\usb-choices.json`, and also settable as `devices.usb.remember` in wsm.toml.
- **Surfaces:**
  - HTTP: `GET /api/devices/usb`; `POST /api/devices/usb/give|return|choice` (412 means confirmation is needed).
  - CLI: `wsm usb devices | give <n> [--force] | return <n> | remember <n> ask|mac|windows`.
  - Manager: Devices, "Devices for macOS only".
  - The older `wsm usb list|attach|detach` is unchanged.
- **Prerequisite:** UsbDk installed (the backend sets `LIBUSB_OPTION_USE_USBDK`). Without it, every device shows
  "Refuse: no capture".

## Bluetooth: a shared virtual controller

**Why.** With no Bluetooth controller, macOS's `bluetoothd` exits with code 1 and launchd restarts it about every
30 s. In the WSM VM that loop has also kernel-panicked the guest twice (`pmap_page_protect` in a `bluetoothd`
`vm_fault`). Passing the PC's Intel radio through would take Bluetooth away from Windows (and macOS does not drive
Intel radios anyway), so the Mac gets a **virtual controller that shares Windows' radio**:

```
macOS bluetoothd ── USB (HCI) ── QEMU wsm-bt ── shared memory ── wsmd: HCI controller emulator ── WinRT ── Windows' radio
```

- **QEMU `wsm-bt`** (`packaging/qemu/wsm-bt/`) is a full-speed USB Bluetooth dongle on `xhci.0`: class E0/01/01,
  HCI commands on the control endpoint, events on interrupt IN 0x81, ACL on bulk 0x02/0x82, the usual empty
  isochronous alternates on interface 1. It holds no Bluetooth logic. QEMU's old `usb-bt-dongle`, which emulated a
  controller inside QEMU, was removed in QEMU 5.0 and never had LE.
- **Identity** (`identity`): `bcm20702` (default) presents 0A5C:21E8, a Broadcom BCM20702A0 USB dongle of the kind
  macOS has driven out of the box for years, with HCI/LMP version 6 (Bluetooth 4.0), manufacturer 15 (Broadcom).
  `generic` presents 1234:5742 with manufacturer 0xFFFF, for comparison if macOS treats the Broadcom identity
  specially. No firmware is uploaded: there is none to upload.
- **Link** (`wsm_bt_link.h`): a section `Local\WSM.Bt.<vm>.shm` (a 4 KiB header plus two 64 KiB single-producer
  rings of H4 records) and two auto-reset events, `Local\WSM.Bt.<vm>.ctrl` (QEMU → wsmd) and `.dev` (wsmd → QEMU).
  wsmd creates them before QEMU starts and reuses a valid section after a wsmd restart. QEMU NAKs its IN endpoints
  while the ring is empty and wakes the endpoint when the event fires. Corrupt ring state is reset, never trusted.
  Both sides publish a heartbeat; a USB reset from macOS is counted in the header and resets the controller.
- **Controller emulator** (`hci_controller.hpp`, pure C++, unit-tested) lives in wsmd, one thread per VM
  (`bt_host.cpp`), and its radio is **WinRT** (`bt_winrt.cpp`): `BluetoothLEAdvertisementWatcher` for scanning,
  `BluetoothLEDevice` + `GattSession` for connections. Windows' own Bluetooth devices are untouched.
- **BD_ADDR** is derived from the VM name (FNV-1a, a public-looking address with the top bits cleared), stable across
  restarts; it is also the dongle's USB serial number.

Settings: `"bluetooth": {"mode": "off" | "virtual", "identity": "bcm20702" | "generic"}` in
`POST /api/settings/devices` (stored in `devices.json`). Like the camera it is a QEMU device: it applies at the next
cold start. Not yet on the Manager's Devices page nor in `wsm.toml` (`[devices]`); set it through the API for now.
`GET /api/settings/devices` (`status.devices`) shows the controller's line: macOS heartbeat, unknown commands macOS
sent (with their opcodes), scanning, advertisement and connection counts, and Windows' last remark ("Bluetooth is
turned off in Windows", a GATT service Windows keeps, ...).

### What the emulated controller does, stage by stage

| Stage | What the Mac gets | Built | Unit-tested | Run on a Mac |
|---|---|---|---|---|
| 1. A controller | `bluetoothd` brings it up: Reset, Read Local Version/Features/Supported Commands/BD_ADDR/Buffer Size, event masks, name, class of device, scan enable, LE features, LE buffer size, accept list, resolving list, LE Rand, LE Encrypt (real AES-128), Write LE Host Supported, ... Classic is a stub that finds nothing (Inquiry completes empty, Create Connection pages out). | yes | yes (`wsm_bt_tests`) | **no** |
| 2. LE scanning | LE Set Scan Parameters/Enable start Windows' watcher (active or passive as macOS asks); each advertisement and scan response becomes an LE Advertising Report, with masks, duplicate filtering and the 31-byte legacy limit honoured. | yes | yes | **no** |
| 3. Connect + GATT | LE Create Connection (direct, or accept list: Windows scans for a listed device and connects to the first that advertises, connectable), retries until macOS cancels, Disconnect both ways, Connection Update, Read Remote Features/Version, RSSI. Over ACL: L2CAP reassembly and fragmentation, Number Of Completed Packets, and an **ATT server that proxies GATT**: the device's database as Windows discovered it (uncached), with stable handles; reads (and Read Blob from a copy), writes, write commands, long writes (Prepare/Execute), and CCCD writes that subscribe through Windows, so notifications and indications reach the Mac. | yes | yes | **no** |

How stage 3 maps ATT onto Windows, and the consequences:

- **The GATT database is read when the connection opens**, before LE Connection Complete is sent. Connecting
  therefore takes as long as Windows' discovery (often 1–5 s). Services Windows keeps for itself (HID over GATT and a
  few others return AccessDenied) are left out; the status line says how many.
- **Handles are WSM's, not the device's.** The Mac sees a compact, deterministic layout (same database, same
  handles). A CCCD is added where a characteristic can notify or indicate but Windows did not list one.
- **Errors**: a GATT protocol error from the device is passed as is; AccessDenied → Insufficient Authorization;
  device unreachable → Unlikely Error; no answer within 25 s → Unlikely Error.
- **Security is Windows'.** SMP Pairing Request is answered Pairing Not Supported and LE Start Encryption is refused.
  A device that needs encryption must be **paired in Windows Settings first**; Windows then encrypts the link and the
  Mac's reads just work. LE credit-based L2CAP channels are refused.
- Windows holds the connection open (`MaintainConnection`) while the Mac has it; if Windows loses it, the Mac gets
  Disconnection Complete (Connection Timeout).

### Feasibility, honestly

- **Stage 1 is the uncertain one, and it decides everything else.** It has not run on a Mac. What can go wrong:
  - **macOS may not accept a non-Apple controller.** Since macOS 12, `bluetoothd` itself checks the controller;
    Hackintosh users with real BCM20702 dongles need **BlueToolFixup** (a Lilu plug-in from acidanthera's
    BrcmPatchRAM, injected by OpenCore like WsmFs) and sometimes boot arguments such as `-btlfxallowanyaddr`. The
    WSM VM may need the same. BrcmPatchRAM itself (firmware upload) is not needed. If `bluetoothd` still exits with
    no BlueToolFixup, that is the first thing to try.
  - **Broadcom vendor commands** (0xFCxx) that macOS sends to a Broadcom identity are answered "Unknown HCI Command",
    as a controller without them would. If `bluetoothd` insists on one, the status line names its opcode and the
    emulator can learn to answer it; that needs one run on a Mac.
  - Whether a working controller also ends the **guest kernel panics** is a hypothesis: the panics happened in the
    crash loop, which a controller removes. If they continue with a controller present, they are a separate bug.
- **Stage 2** follows once stage 1 works. Windows decides the scan timing (macOS's interval/window are accepted and
  ignored) and only legacy advertising reaches the Mac (a Bluetooth 4.0 controller has no extended advertising).
  macOS's Bluetooth settings list only some LE devices by design; a CoreBluetooth scanner app shows all of them.
- **Stage 3** works for **ordinary GATT devices** (heart-rate straps, sensors, scales, lights, BLE serial modules,
  development boards), with the limits above. It cannot give the Mac:
  - **BLE keyboards, mice and game controllers (HID over GATT)**: Windows reserves the HID service. Keep them paired
    with Windows and share them with [input sharing](#input-devices).
  - **Pairing from the Mac**, bonding keys on the Mac, or anything that needs them (LE Secure Connections initiated by
    macOS, privacy with the Mac's own IRK).
  - **The Mac as a peripheral**: advertising commands are accepted and ignored, so nothing sees the Mac.
- **Never, whatever is built:** **Continuity** (Handoff, Universal Clipboard, Unlock with Apple Watch, iPhone
  Mirroring), **AirDrop** and **Sidecar** need Apple's Bluetooth + Wi-Fi (AWDL) stack on Apple radios with the Mac's
  identity in iCloud. **Classic Bluetooth** is not emulated: headphones (A2DP/HFP) stay paired with Windows, and WSM
  Speakers/Microphone route the Mac's sound to them.
- The `WSMBUS_CLASS_BLE` = 6 class in `wsm_bus_devices.h` stays reserved and unused: an app-level BLE bridge over the
  bus was the earlier idea, now replaced by the controller, which needs no Mac software.

Alternative for a Mac that must have *real* Bluetooth: give it a spare Broadcom USB dongle with the dedicated device
flow above (Continuity still fails: no AWDL).

## Wi-Fi

**Passthrough is impossible.**

- Wi-Fi is a PCIe card owned by Windows. WHPX (QEMU's accelerator on Windows) has no PCIe device assignment, so the
  card cannot be handed to the VM.
- macOS has no drivers for Intel or Realtek Wi-Fi either.
- The Mac reaches the network through WSM's virtual NIC (NAT or bridged), whatever Windows is connected to.

**What a cosmetic bridge can show** (`wifi_status = true`):

- wsmd reads the SSID, signal and band (`WlanQueryInterface`, `wifi_status.cpp`).
- It sends them every 5 s as a `STATUS_JSON` frame on the STATUS channel, ≤ 4 KiB, with the SSID sanitized
  (`host_status.hpp`).
- On Windows 11 24H2+ the SSID needs location permission. wsmd then sends `ssid_hidden_by_privacy` and the signal
  only.
- **No Mac consumer reads it yet.** The natural place is the WSM Companion menu-bar app
  ([companion.md](companion.md)), whose status panel already shows host facts sent over the guest-host channel. It
  could add "PC Wi-Fi: Home · 82%" by reading the STATUS channel through libwsmbus. Not done here: the Companion
  arrived on `feature/all` after this work. `wsmbusctl list` shows the channel.
- WSM does not and will not ship a fake 802.11 driver. macOS would show a Wi-Fi interface that cannot join anything.

## Building

All Mac builds run **on the macOS dev VM over ssh, never on the owner's real Mac**, and only compile and sign;
installing is separate.

| Piece | Build | Install |
|---|---|---|
| QEMU with `wsm-bus-pci` + `wsm-uvc` + `wsm-bt` | `packaging/qemu/virtio-fs-wsm/0-rebuild-all.sh` (calls `packaging/qemu/wsm-bus/add-to-tree.sh`, `packaging/qemu/wsm-uvc/add-to-tree.sh` and `packaging/qemu/wsm-bt/add-to-tree.sh`) | replace the QEMU in `runtime\reims-ctl\qemu\current` (keep the old one) |
| WsmBus.kext, libwsmbus, wsmbusctl | `src/wsm-guest-agent/bus/kext/build.sh [ssh-host]` (fails on any non-public KPI import) | `inject-kext.sh WsmBus.kext` (an OpenCore Kernel > Add entry; remove it to uninstall) |
| WSM Audio plug-in | `src/wsm-guest-agent/audio/build.sh [ssh-host]` (signed with "WSM Dev Signing" if the VM has it, ad hoc otherwise) | `sudo sh install.sh WSMAudio.driver.tgz` in the guest; `--remove` to undo |
| WSM Camera.app (extension route only) | `src/wsm-guest-agent/camera/extension/build.sh [ssh-host]` | open the app once, allow the extension (SIP off or Developer ID) |
| wsmd, CLI, Manager | the normal Windows CMake / MSBuild builds (`wsm-devices` static library; `bt_winrt.cpp` needs the Windows SDK's C++/WinRT headers and links `windowsapp`) | the usual installer |

To type-check `bt_winrt.cpp` on Linux: build `cppwinrt` from github.com/microsoft/cppwinrt (its CMake build runs on
Linux), run it on the `.winmd` files of the `Microsoft.Windows.SDK.Contracts` NuGet package
(`cppwinrt -in ref/netstandard2.0 -out proj`), then
`x86_64-w64-mingw32-g++-posix -std=c++20 -fsyntax-only -DNOMINMAX -Iproj -Isrc/wsm-runtime/include src/wsm-runtime/src/devices/bt_winrt.cpp`.

## First-run test plan (disposable dev VM only)

Use a **throwaway macOS VM** (a copy of the dev VM's disk, or a restore point taken just before). Never use the
owner's daily Mac or daily WSM VM. Stop at the first failure and collect `logs\runtime.log`, `wsmbusctl info`, and
`log show --last 5m --predicate 'sender CONTAINS "WsmBus" OR subsystem CONTAINS "com.wsm"'` from the guest.

1. **QEMU.**
   - Rebuild with both devices.
   - `qemu-system-x86_64 -device help | findstr wsm` lists `wsm-bus-pci`, `wsm-uvc` and `wsm-bt`.
   - Boot the test VM with **all devices off**: it must behave exactly as before.
2. **Bus.**
   - Inject WsmBus.kext into the test VM's OpenCore and set `[devices] bus = true`.
   - Cold-start macOS.
   - Check `kextstat | grep WsmBus`, then `wsmbusctl info` (host epoch, BAR1 cache mode).
   - Run `wsmbusctl echo 10000 64` and note p50/p99.
   - Restart wsmd while macOS runs: the bus must come back with a new epoch.
3. **Audio.**
   - Install the plug-in and turn on WSM Speakers/Microphone.
   - Restart macOS.
   - System Settings > Sound lists both devices.
   - Play a 1 kHz tone for 10 minutes and listen for clicks. In the Manager, the bus status tooltip shows underruns
     and drift ppm, which should settle within ±100 ppm.
   - Record in QuickTime: Windows' microphone indicator appears only while recording, and the TCC prompt appears once.
   - Change the Windows "Mac (WSM)" volume: the Mac slider follows, and the other way round.
4. **Camera (UVC).**
   - Set Webcam in macOS to USB webcam and restart macOS.
   - `system_profiler SPCameraDataType` lists "WSM Camera".
   - Photo Booth and FaceTime show the picture. Try each offered size.
   - Close the app: the Windows camera light goes off within a few seconds.
   - If the picture stutters, try `transfer = "bulk"`.
5. **Input.**
   - Turn on sharing with an Xbox controller.
   - `ioreg -p IOService -l | grep -i WsmBusHID` shows a gamepad. A game or a HID tester app sees the buttons and
     sticks. Rumble works.
   - Switch focus to a Windows app: with "While WSM is in front" input stops, and no key or button stays pressed.
   - Keyboard "Always" on a spare keyboard: check typing, then the **horizontal scroll direction** of a tilt wheel
     (AC Pan sign).
6. **USB dedicated.**
   - Install UsbDk on Windows.
   - `wsm usb devices`: the PC's only keyboard must show a Confirm warning, the WSM disk a Refuse.
   - Give a **spare** USB stick or Bluetooth dongle to macOS, then return it.
   - Set it to `remember mac` and restart macOS: it is given automatically, and it returns to Windows when macOS
     shuts down.
7. **Bluetooth**, one stage at a time; stop at the first failure and keep the device status line and
   `log show --last 5m --predicate 'process == "bluetoothd"'`.
   - Stage 1: set `bluetooth.mode = "virtual"` and cold-start. `system_profiler SPUSBDataType` shows the dongle
     (0A5C:21E8); `system_profiler SPBluetoothDataType` shows a controller with WSM's address; `pgrep bluetoothd`
     keeps the same PID for 5 minutes (no restart loop); the status line shows the Mac's heartbeat and lists any
     unknown commands. If `bluetoothd` still exits: inject BlueToolFixup (with Lilu) and retry, then try
     `identity = "generic"`, and send back the unknown opcodes.
   - Stage 2: with a BLE device advertising near the PC, a CoreBluetooth scanner (LightBlue, nRF Connect for Mac)
     lists it with a plausible RSSI; the status line's advertisement count grows only while the Mac scans. Turn
     Bluetooth off in Windows: the status line says so, and Windows' own devices behave as before throughout.
   - Stage 3: connect to a heart-rate strap or a dev board from the scanner app: services and characteristics
     appear, reads and writes work, notifications stream. Disconnect from the Mac, then walk the device out of range
     and check that the Mac notices. A device that needs pairing: pair it in Windows Settings first.
   - Throughout: a Windows Bluetooth mouse or headset keeps working.
8. **Wi-Fi status.** Turn it on, then check the STATUS channel with `wsmbusctl list`. The SSID may be hidden by
   Windows location privacy.
9. **Rollback.** Turn every device off and cold-start: the QEMU command line has no `wsm-` devices. Remove WsmBus.kext's
   OpenCore entry and the audio plug-in (`install.sh --remove`), and macOS behaves as before.

## Risks

- **Nothing has run for real.** The QEMU devices were syntax-checked against stubs, not built in the QEMU tree. The
  kext was not linked. The Windows code was not run.
- **Kexts.** WsmBus.kext relies on OpenCore injection with SIP on, as WsmFs does.
  - A kext that panics takes the VM down. Hence the disposable VM, and the kext stays idle without the PCI device.
  - Reloading needs a reboot (`kextunload` of an injected kext is unreliable).
  - macOS updates can tighten third-party kext loading. Watch for that on each macOS major release.
- **Private and restricted APIs.**
  - XInput ordinal 100 (`XInputGetStateEx`, for the Guide button) is undocumented. It falls back to `XInputGetState`
    if missing.
  - No private macOS API is used. The restricted entitlements (HID virtual device, system extension) are exactly what
    this design avoids.
- **Signing.**
  - The audio plug-in is expected to load ad hoc or self-signed, as third-party HAL drivers distributed outside the
    App Store do. Not verified: if coreaudiod's helper on macOS 26 refuses it, step 3 shows nothing in Sound settings
    and `log show` names the code-signing reason.
  - The camera extension needs a Developer ID or SIP off.
- **Exclusive Windows devices.** While the Mac uses the webcam, Windows apps cannot. A dedicated USB device is
  invisible to Windows until it is returned. Guard rails and auto-return limit the damage.
- **Privacy.** Microphone and camera are opened only on demand from the Mac, and only with Windows consent on. HID
  channels stay inside the kext, and user processes cannot open them.
- **Section security.** The bus and UVC sections live in `Local\` with the default DACL: any process of the same
  Windows user can read them. That is the same trust boundary as wsmd's loopback API.
- **Bluetooth acceptance.** The emulated controller has never been brought up by a real `bluetoothd`; macOS may need
  BlueToolFixup or an answer to a vendor command first (see [Feasibility](#feasibility-honestly)). The QEMU device was
  checked against the current QEMU source's APIs, not built in the QEMU tree.
- **Bandwidth.** UVC high-speed iso limits uncompressed video to about 640×480@30 YUY2. 720p and 1080p need a camera
  with MJPEG.

## Code and tests

| Area | Host (Windows / pure) | Mac | Tests (Linux) |
|---|---|---|---|
| Settings | `devices/device_settings.hpp`, `device_host.*`, wsmd `/api/settings/devices`, `/api/devices/endpoints` | | `wsm_device_settings_tests`, `wsm_wsmfile_tests` |
| Audio | `devices/audio/*.hpp`, `src/devices/wasapi_audio.cpp` | `src/wsm-guest-agent/audio/` | `wsm_audio_dsp_tests`, `wsm_audio_guest_tests` |
| Camera | `devices/camera/*.hpp`, `src/devices/mf_camera.cpp`, `packaging/qemu/wsm-uvc/` | `src/wsm-guest-agent/camera/` | `wsm_camera_tests`, `wsm_camera_guest_tests`, `wsm_uvc_guest_tests` |
| Input | `devices/input/*.hpp`, `src/devices/raw_input.cpp` | `bus/kext/WsmBusHIDDevice.*` | `wsm_input_tests` |
| USB | `devices/usb/dedicated.hpp`, `src/usb_dedicated_backend.hpp` | | `wsm_usb_dedicated_tests` |
| Wi-Fi | `devices/status/host_status.hpp`, `src/devices/wifi_status.cpp` | | `wsm_status_tests` |
| Bluetooth | `devices/bluetooth/` (`hci.hpp`, `hci_controller.hpp`, `att_server.hpp`, `ble_backend.hpp`, `bt_link.hpp`, `wsm_bt_link.h`, `bt_config.hpp`), `src/devices/bt_host.cpp`, `src/devices/bt_winrt.cpp`, `packaging/qemu/wsm-bt/` | none (macOS's own stack) | `wsm_bt_tests` (controller, ATT, L2CAP), `wsm_bt_guest_tests` (USB side, rings) |

Run: `sh tests/bus/run.sh` (gcc + ASan/UBSan; `CC=clang CXX=clang++` also works but skips two suites, because the
shared `mini_json.hpp` does not build with clang and libstdc++ 13). The Windows CMake build adds every suite as a
CTest test.
