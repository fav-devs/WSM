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
  HCI commands on the control endpoint (a class request with any bRequest: Linux sends 0, macOS 12+ sends 0xE0),
  events on interrupt IN 0x81, ACL on bulk 0x02/0x82, the usual empty isochronous alternates on interface 1. It holds no Bluetooth logic. QEMU's old `usb-bt-dongle`, which emulated a
  controller inside QEMU, was removed in QEMU 5.0 and never had LE.
- **Identity** (`identity`): `bcm20702` (default) presents 0A5C:21E8, a Broadcom BCM20702A0 USB dongle of the kind
  macOS has driven out of the box for years, with HCI/LMP version 6 (Bluetooth 4.0), manufacturer 15 (Broadcom),
  and answers the Broadcom vendor commands (0xFCxx) a BCM20702 in ROM answers. `apple` presents 05AC:8281 ("Apple
  Inc.", "Bluetooth USB Host Controller", a Broadcom module of the kind built into older Macs), `intel` 8087:0029
  (manufacturer 2), `generic` 1234:5742 with manufacturer 0xFFFF. No firmware is uploaded: there is none to upload.
- **Name** (`product`): the USB product string, which macOS uses as the device's IORegistry name. `bcm20702`, `apple`
  and `intel` are all called "Bluetooth USB Host Controller", because `bluetoothd` on macOS 12+ looks a built-in USB
  controller up by that name ([third run](#bluetoothd-looks-the-controller-up-by-name-third-run-on-a-mac-macos-2673)).
  `generic` is "WSM Bluetooth". `product` overrides it, e.g. `"BCM20702A0"`, the chip's own name that `bcm20702` used
  before.
- **Layout** (`layout`): `bluetooth` (E0/01/01 at device level; the default for `bcm20702`, `intel`, `generic`),
  `broadcom` (vendor class FF/01/01 at device and interface level plus a vendor interface 2 and a DFU interface 3,
  like real BCM20702 dongles and Apple's modules; the default for `apple`), or `composite` (class 0 at device level, which macOS 12+'s bluetoothd skips,
  E0/01/01 on the interfaces). See [when macOS does not take the dongle](#bluetooth-when-macos-does-not-take-the-dongle).
- **Link** (`wsm_bt_link.h`): a section `Local\WSM.Bt.<vm>.shm` (a 4 KiB header plus two 64 KiB single-producer
  rings of H4 records) and two auto-reset events, `Local\WSM.Bt.<vm>.ctrl` (QEMU → wsmd) and `.dev` (wsmd → QEMU).
  wsmd creates them before QEMU starts and reuses a valid section after a wsmd restart. QEMU NAKs its IN endpoints
  while the ring is empty and wakes the endpoint when the event fires. Corrupt ring state is reset, never trusted.
- **The link never stops the Mac from starting.** wsmd keeps the link from the start until QEMU has run and then
  been stopped for 15 s, or for 3 minutes if QEMU never comes (`link_lifetime.hpp`; the camera mailbox follows the same
  rule). Before, the first 2-second "not running" check after the start closed it before QEMU opened it, and QEMU
  failed with "no Bluetooth link". If the link is missing anyway, `wsm-bt` starts unplugged (a warning in QEMU's log)
  and plugs the dongle in as soon as the link appears. While macOS runs with `wsm-bt` and wsmd has no link (wsmd
  restarted, or QEMU started without it), wsmd makes it once. `runtime.log` says each time: "virtual devices: Bluetooth
  link Local\WSM.Bt.<vm>.shm ready for this start", "... ready while macOS runs (kept the one QEMU still had)", "... not
  made for this start: CreateFileMappingW failed (Windows error 5) (macOS runs without the Bluetooth dongle)", "links
  closed (macOS stopped)".
  Both sides publish a heartbeat; a USB reset from macOS is counted in the header and resets the controller.
- **Controller emulator** (`hci_controller.hpp`, pure C++, unit-tested) lives in wsmd, one thread per VM
  (`bt_host.cpp`), and its radio is **WinRT** (`bt_winrt.cpp`): `BluetoothLEAdvertisementWatcher` for scanning,
  `BluetoothLEDevice` + `GattSession` for connections. Windows' own Bluetooth devices are untouched.
- **BD_ADDR** is derived from the VM name (FNV-1a, a public-looking address with the top bits cleared), stable across
  restarts; it is also the dongle's USB serial number.

Settings: `"bluetooth": {"mode": "off" | "virtual", "identity": "bcm20702" | "apple" | "intel" | "generic",
"layout": "" | "bluetooth" | "broadcom" | "composite", "product": "" | NAME}` (`""`: the identity's default; NAME is
at most 31 of `A-Z a-z 0-9 . _ -`, because it is one QEMU argument word) in
`POST /api/settings/devices` (stored in `devices.json`). Like the camera it is a QEMU device: it applies at the next
cold start. Not yet on the Manager's Devices section (Devices & Notifications) nor in `wsm.toml` (`[devices]`); set it through the API for now.
`GET /api/settings/devices` (`status.devices`) shows the controller's line: macOS heartbeat, HCI commands, unknown
commands macOS sent (with their opcodes), vendor commands answered, what the USB side saw ("USB: configuration 1, 12
HCI commands, 0 refused requests", or the last refused setup packet), scanning, advertisement and connection counts, and Windows' last remark ("Bluetooth is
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
    BrcmPatchRAM, injected by OpenCore) and two NVRAM keys. The WSM VM very likely needs the same; see
    [shipping BlueToolFixup](#shipping-bluetoolfixup-step-by-step). BrcmPatchRAM itself (firmware upload) is not
    needed.
  - **Broadcom vendor commands** (0xFCxx) that a BCM20702 in ROM answers are answered (Write BD_ADDR, the firmware
    download commands as no-ops, Read Verbose Config, Read USB Product, ...); any other is "Unknown HCI Command" and
    the status line names its opcode.
  - The first run on a Mac (macOS 26) enumerated the dongle but macOS sent no HCI command; the cause and what changed
    are [below](#bluetooth-when-macos-does-not-take-the-dongle).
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

## Bluetooth: when macOS does not take the dongle

**The first run on a Mac** (macOS 26, `bluetooth.mode=virtual`, identity `bcm20702`, a cold start):

- The dongle enumerates: `ioreg` shows `BCM20702A0`, 0A5C:21E8, `bDeviceClass` 224 / `bDeviceSubClass` 1, an
  `IOUSBHostDevice` "registered, matched, active". IOBluetoothFamily 9.0.0 is loaded and an
  `IOBluetoothHCIController` exists.
- The device has **no child nodes**: no `IOUSBHostInterface`, no Bluetooth transport. Nothing set a configuration.
- wsmd's status line: "0 commands, not scanning". **macOS never sent an HCI command** that reached wsmd.
- `bluetoothd` still exits with code 1 every 20–30 s.
- `system_profiler SPBluetoothDataType` shows "Chipset BCM_4350C2, Transport UART, Vendor 0x004C, Address NULL,
  State Off". That is the **built-in controller the SMBIOS model promises** (WSM's Macs are iMac20,1, whose Bluetooth
  is a UART module), not the dongle. It is what `bluetoothd` reports when it finds no hardware.
- `IOServiceDEXTEntitlements` = `com.apple.developer.driverkit.transport.usb` is on the device. That property is on
  **every** `IOUSBHostDevice` since macOS 10.15 (it says which entitlement a DriverKit driver would need). It is no
  sign that Bluetooth moved to a dext.

**Likeliest causes, ranked.** This is from public sources only (Apple's open-source IOUSBHostFamily headers,
acidanthera's BrcmPatchRAM/BlueToolFixup and OpenIntelWireless' IntelBluetoothFirmware/IntelBTPatcher, Linux btusb,
OpenCore Legacy Patcher). Nothing here has been run on a Mac yet.

| # | Cause | Evidence | What changed | Confidence |
|---|---|---|---|---|
| 1 | **The HCI command request was refused.** Since macOS 12 the USB transport sends HCI commands as a class request to interface 0 with **bRequest 0xE0** (IntelBTPatcher replays Apple's request in exactly that form). wsm-bt took only bRequest 0 (what Linux sends and the spec suggests) and STALLed everything else. A transport whose first HCI Reset fails gives up and detaches, which leaves no child nodes. | 0 commands at wsmd; no children; `bluetoothd` exit 1 | wsm-bt takes a class OUT request to the device or interface 0 with **any** bRequest as an HCI command. It counts USB-level HCI commands and STALLs, and remembers the last refused setup packet. The status line shows "USB: configuration 1, 12 HCI commands, 0 refused requests" or "USB: not configured, …, 3 refused requests (last: 21 e0 0000 0000 0003)". | high: it explains every symptom, but it is inferred from source |
| 2 | **No transport matches a device-level E0/01/01.** Real BCM20702A0 dongles and Apple's own Broadcom modules are **vendor class FF/01/01** at device level (Linux btusb matches `0a5c`/`05ac` with `ff,01,01`). If the macOS 26 transport's personalities match only that, or only on interfaces, nothing claims our device, nothing sets a configuration, and no children appear. | no children | `layout=broadcom` (FF/01/01, plus vendor interface 2 and DFU interface 3, like the real dongle) and `layout=composite` (class 0: macOS's composite driver sets the configuration and the E0/01/01 interfaces get matched one by one). `wsmg bluetooth diag` prints the Bluetooth transports' IOKit personalities, which settles this. | medium |
| 3 | **`bluetoothd`/BlueTool reject a third-party controller.** Since macOS 12 much of the stack is in user space. `bluetoothd` and BlueTool check the vendor (0x0A5C/Broadcom only), the chipset, the board-id and the address. They also look for the internal controller the model has (UART on iMac20,1). Every Hackintosh with a USB dongle needs BlueToolFixup (2.7.2+ on macOS 26) and two NVRAM keys. Even with the USB side fixed, this alone keeps `bluetoothd` exiting. | `bluetoothd` exit 1; the UART placeholder | `wsmg bluetooth nvram`, `install` and [the plan below](#shipping-bluetoolfixup-step-by-step) | high that it will be needed after 1–2 |
| 4 | **Firmware-download expectations.** BlueTool's automatic firmware update and BrcmPatchRAM's flow use Broadcom vendor commands (Download Minidriver 0xFC2E, Write RAM 0xFC4C, Launch RAM 0xFC4E, Read Verbose Config 0xFC79, Read USB Product 0xFC5A, Read FW Info 0xFCFE, ...). Unknown commands answered "Unknown HCI Command" can make it give up. | none yet (no command arrived) | answered as a BCM20702 in ROM would (download commands succeed as no-ops); a DFU interface that reports appIDLE in `layout=broadcom` | medium-low |
| 5 | **A VID/PID allowlist.** BrcmBluetoothInjector (a codeless kext that only adds matching personalities) has been obsolete since macOS 12, so the kernel side matches on class, not on a list. The vendor check that does exist is in `bluetoothd` (cause 3). | BrcmPatchRAM README | identities `apple` (05AC:8281, `layout=broadcom`) and `intel` (8087:0029) to compare | low |
| 6 | **A DriverKit transport.** | the dext entitlement property (generic, see above) | none needed; `wsmg bluetooth diag` lists system and driver extensions | low |
| 7 | **bcdDevice, strings, serial number.** | | identities use the real devices' values | negligible |

BlueToolFixup's patches are in user space only (`bluetoothd`, BlueTool). It adds no IOKit matching, so it cannot fix
causes 1 or 2. The USB side has to bind first. Lilu and BlueToolFixup are not needed for the dongle to enumerate.

**What to run, in this order.** Each step is one cold start; stop at the first that works.

1. **Rebuild QEMU (wsm-bt) and wsmd** from `feature/all`, and change nothing else. Read the status line in
   `GET /api/settings/devices`:
   - "USB: configuration 1, N HCI commands" with N > 0: the USB side works (cause 1). Go to step 2 if `bluetoothd`
     still exits.
   - "USB: configuration 1, 0 HCI commands": an interface driver bound but sent nothing. Run `wsmg bluetooth diag` and
     send the result.
   - "USB: not configured, 0 HCI commands, 0 refused requests": nothing matched (cause 2). Run `wsmg bluetooth diag`, then try
     `"layout": "broadcom"`. (Not `composite`: bluetoothd skips class 0 devices, see
     [what its lookup checks](#what-bluetoothds-lookup-checks-disassembly-macos-2673).)
   - "… refused requests (last: …)": macOS sent a request wsm-bt does not know. The setup packet is in the line.
2. **The NVRAM keys alone**: `wsmg bluetooth nvram`, then restart the Mac. This is the cheapest
   experiment, and it touches neither OpenCore nor kexts. (`-btlfxnvramcheck` is no substitute on macOS 26: it only
   works on 14 and older.)
3. **Lilu + BlueToolFixup**: build a guest payload with the two kexts in its `bin/` (`build-guest-bundle.py
   --prebuilt`, step 3 of the plan below), let the host `wsmg install` it, then `wsmg bluetooth install` and a cold
   start.
4. **The internal-port USB map**: `wsmg bluetooth usbmap` (`install` does it when the dongle is attached), then a
   restart. Needed on macOS 12+: see [the next section](#macos-12-wants-an-internal-port-second-run-on-a-mac-macos-2673).
   The dongle must also be called "Bluetooth USB Host Controller", which a QEMU built from `feature/all` after the
   [third run](#bluetoothd-looks-the-controller-up-by-name-third-run-on-a-mac-macos-2673) does. `wsmg bluetooth ports`
   says whether it is.
5. **`wsmg bluetooth install --boardid`** if `bluetoothd`'s log complains about the board or platform (`-btlfxboardid`, off by default on
   macOS 14+). Add `-btlfxallowanyaddr` to boot-args if it complains about the address.
6. **Other identities**: `"identity": "apple"` (Apple's own VID, `layout=broadcom`), then `"intel"`.

The diagnostics run in the Mac as the admin user and are read-only:

```bash
wsmg bluetooth diag 30
```

`wsmg bluetooth diag` runs the payload's `src/wsm-guest/agent/wsm-bt-diag.sh`. The argument is the number of minutes of
logs to collect. It writes
`/tmp/wsm-bt-diag-<time>/` and a `.tgz` of it:

| File | Contents |
|---|---|
| `system.txt` | the macOS version, `csrutil`, model and board-id, boot-args, the Bluetooth NVRAM keys |
| `usb.txt`, `usb-full.txt` | `ioreg -r -n BCM20702A0 -l -w0` (and the other identities' names), every `IOUSBHostDevice`, the IOUSB plane |
| `ports.txt` | `wsmg bluetooth ports` (every xHCI port's number and type, the dongle's name and port), the port and controller nodes |
| `bluetoothd.txt` | the strings near `bluetoothd`'s USB controller lookup (names, classes, keys), and the USB plane's Bluetooth names |
| `stack.txt` | `IOBluetooth*` objects, the transports' personalities, `kmutil`/`kextstat`, `systemextensionsctl list`, `launchctl print system/com.apple.bluetoothd`, `system_profiler SPBluetoothDataType` |
| `logs-*.txt` | `log show` for subsystem `com.apple.bluetooth`, for `bluetoothd`/BlueTool, for the kernel with "IOUSB"/"Bluetooth", for Lilu/btlfx, and for launchd's respawns |
| `crashes.txt` | `bluetoothd` crash reports and panic reports |
| OpenCore (with passwordless sudo) | Kernel > Add (order, enabled), the Bluetooth NVRAM keys, boot-args, the SMBIOS model, OpenCore's version |

It never collects the serial number, MLB, ROM or UUIDs.

To check that the QEMU devices compile, without Windows: `sh packaging/qemu/check/check-devices.sh <a configured QEMU
build dir>` compiles `wsm-bt.c` and `wsm-uvc.c` against that QEMU's headers, with a stand-in `windows.h`. It catches
errors such as the missing `qemu/cutils.h` include.

### macOS 12+ wants an internal port (second run on a Mac, macOS 26.7.3)

**What the run showed:**
- All three layouts enumerate. Only `composite` gets `IOUSBHostInterface` children, and no driver attaches in any of
  them. That is expected: since macOS 12 no kernel driver takes a USB Bluetooth controller.
- With Lilu 1.7.2 and BlueToolFixup 2.7.2 loaded, `system_profiler` says Transport **USB** (it was UART), so
  BlueToolFixup's patches work. But the Address is still NULL.
- `bluetoothd` restarts about 3 times a minute, logging this once a second:

  ```
  [bm3_usb][IOThreadFunc] -- USB -- calling GetProductAndVendorID()
  [bm3_usb][GetProductAndVendorID] -- Use internal Bluetooth USB Host Controller
  [bm3_usb][IOThreadFunc] -- USB -- Can't obtain vendorID and productID -- try again
  ```

**What that means.** `bluetoothd` now drives USB controllers itself (bm3_usb), and it takes only one on an
**internal** USB port: port type 255. A real Mac declares its ports in a USB map (IOUSBHostFamily). A hackintosh ships
one as a codeless kext and marks its Bluetooth port internal; that is the usual advice for USB Bluetooth since
macOS 12. QEMU's xHCI has no ACPI `_UPC` for its ports, so none is internal, and the dongle sits on an ordinary port
(`AppleUSB20XHCIPort@05a00000`, port 10). The device's own descriptors cannot change that: the type belongs to the
port, not the device. This is reasoned from public sources and the log above, and not yet confirmed on the Mac.

**The fix: `wsmg bluetooth usbmap`.**
- It reads the IORegistry, finds the dongle (any wsm-bt identity), its port and its xHCI controller, and writes
  `WsmUSBMap.kext`. That is a codeless kext with one `AppleUSBHostMergeProperties` personality, matching the controller
  by name and class, for this Mac's model.
- It lists **every** port of that controller as it is now, because a map that leaves a port out turns it off. Only
  the dongle's port changes, to 255.
- Each port carries both key generations: `UsbConnector`/`port`, and macOS 26's `usb-port-type`/`usb-port-number`.
  OpenCore Legacy Patcher writes the newer keys for Tahoe in its `USB-Map-Tahoe.kext`.
- The kext goes into OpenCore like the others, through `inject-kext.sh`, with an empty `ExecutablePath`. OpenCore
  skips a codeless kext whose executable path points nowhere, so `inject-kext.sh` now leaves it empty when there is no
  executable.
- `wsmg bluetooth install` does it too when the dongle is attached. `wsmg bluetooth remove` takes it out.
- `wsmg bluetooth ports` (read-only) shows every port's number and type, and whether the dongle's port is internal.
  `wsmg bluetooth status` ends with that line.

If the dongle moves to another port (other USB devices added to the VM), run `wsmg bluetooth usbmap` again.

The third run showed the internal port alone is not enough: see the next section.

### bluetoothd looks the controller up by name (third run on a Mac, macOS 26.7.3)

**What the run showed.** With `WsmUSBMap.kext` loaded, `wsmg bluetooth ports` reports the dongle's port as internal
(255), so the map matched. `bluetoothd`'s log did not change ("Use internal Bluetooth USB Host Controller", then
"Can't obtain vendorID and productID", once a second), the Address is still NULL and wsm-bt saw 0 HCI commands.
(`wsm-bt-usbmap.sh` also had two `cond ? a : b` printf arguments that BSD awk rejects; they are parenthesised now.)

**What that means.** "Use internal Bluetooth USB Host Controller" is literal: on the internal-controller path (the one
`-btlfxboardid` selects, which is what turned Transport from UART into USB) `bm3_usb` looks for the IORegistry entry
**named** "Bluetooth USB Host Controller" and reads `idVendor`/`idProduct` from it. That is the product string of
Apple's built-in USB modules. A USB device's registry name is its product string, and wsm-bt's `bcm20702` identity
said "BCM20702A0", so the lookup found nothing. The evidence:
- IntelBluetoothFirmware, the driver most macOS 12+ USB Bluetooth users run, renames its device for exactly this:
  `if (version_major >= 21) m_pDevice->setName("Bluetooth USB Host Controller");` ("Monterey+") after it loads the
  firmware.
- No kernel personality is involved. Since macOS 12 `IOBluetoothFamily` has no USB transport for Bluetooth controllers
  (BrcmBluetoothInjector, which injected one, does nothing there), and `bluetoothd` opens the USB device from user
  space. That `IOUSBHostInterface@0/@1` and `AppleUSBHostCompositeDevice` are the only children is normal. `wsmg
  bluetooth diag` lists the shipped transports' personalities (`stack.txt`) and the strings near bluetoothd's lookup
  (`bluetoothd.txt`) to confirm both on the Mac.

**The fix.** wsm-bt's `bcm20702` (and `intel`) identities now carry the product string "Bluetooth USB Host
Controller", keeping Broadcom's 0A5C:21E8, which BlueToolFixup's vendor patch expects. That needs the rebuilt QEMU.
`bluetooth.product` sets another name (`"BCM20702A0"` gives the old one back). `wsmg bluetooth ports` prints the
dongle's name and says whether it is the one bluetoothd looks for. The USB map stays: the device is found by
vendor and product id, so the map does not change with the name.

The name was needed, but it was not the whole story: see the next section.

### What bluetoothd's lookup checks (disassembly, macOS 26.7.3)

**What the run showed.** With the new name and the internal port, nothing changed. The diag showed the device with
`"bDeviceClass" = 0` and an `AppleUSBHostCompositeDevice` child: the VM was still on `"layout": "composite"` from the
first run's experiments.

**What the code does.** From `llvm-objdump` of the x86_64 slice of `/usr/sbin/bluetoothd` (25G342). The copy came
through the page cache, so it carries BlueToolFixup's in-memory patches. `IOThreadFunc` (0x1000ee16a) inlines
`GetProductAndVendorID`, and `Found_USB_Dongle` (its class check at 0x1000e9b9d) runs the same loop first:
1. `IOServiceGetMatchingServices(IOServiceMatching("IOUSBHostDevice"))`: every USB device, with no other match keys.
2. For each device, `IORegistryEntryCreateCFProperties`. `idProduct`, `idVendor`, `bDeviceClass` and `locationID` must
   all be numbers.
3. **`bDeviceClass` must be 0xE0, 0xEF or 0xFF** (`bDeviceClass - 0xE0 <= 0x1f` and bit set in `0x80008001`).
   Anything else is skipped **without a log line**. That is why "Found USB Device" never appeared: wsm-bt's
   `composite` layout has class 0 at device level.
4. 05AC:110A (Apple's USB-C headphone adapter) and 0451:3410 (a TI device) are ignored.
5. `Found_USB_Dongle` (the external path): any other vendor (the `cmp edx, 0x0A5C` branch is BlueToolFixup's patched
   `jmp`) goes to `FoundBluetoothInterfaces()`, which opens the device and walks its interfaces and endpoints. If one
   passes, the dongle is external, and `gUseInternalController` is the inverse of "found an external dongle".
6. `GetProductAndVendorID` (the internal path): a device whose `"USB Product Name"` equals
   "Bluetooth USB Host Controller" (`CFStringCompare`) is the internal controller, and its idVendor/idProduct are
   used. Otherwise the external dongle's are used. With neither: "Can't obtain vendorID and productID -- try again",
   once a second for 15 seconds, then bluetoothd gives up and launchd restarts it.

No port type, `UsbConnector` or IORegistry name is read here. The USB map is harmless, but this code does not need
it. The product string matters for the internal path only.

**The fix.** Use a layout with a Bluetooth class at device level: `"layout": ""` (the identity's own, `bluetooth`, E0/01/01)
or `"broadcom"` (FF/01/01). `composite` never works on macOS 12+. `wsmg bluetooth ports` now prints the dongle's
`bDeviceClass` and says whether bluetoothd takes it.

### Where bluetoothd's init stopped: Read FW Info 0xFCFE (disassembly, macOS 26.7.3)

**What the run showed.** With layout `bluetooth` (class E0), bluetoothd took the dongle with both `bcm20702` and
`apple`: 87 and 105 HCI commands. But it was relaunched every 10 s or so, the address stayed NULL and the state Off.
About 3 commands per launch: Reset, 0xFC79 (answered) and 0xFCFE (Unknown HCI Command).

**What the code does.** The stack init (`MobileBluetooth/Stack`) is a table of steps (0x100aad2c8). Each step sends
one command, and its callback either moves on to the next step or, on any status other than 0, logs "%s failed" and
ends the init with that status. Then bluetoothd gives up and launchd relaunches it. For a Broadcom chip the order is:
1. Write BD_ADDR, Init Done, Set Random Seed: only for some chipsets (skipped here).
2. **HCI Reset** (0x0C03).
3. **Read Verbose Config Version Info, 0xFC79** (`_BCM_ReadVerboseConfigVersionInfo`): the reply is status, chip id
   (u8), u8, u16, u16. The chip id sets bluetoothd's internal chipset: 63 (0x3F, BCM20702) gives chipset 2, shown as
   "BCM_4350C2". 0x49, 0x5C, 0x50, 0x66, 0x7E, 0x85, ... give others; an unknown id gives 1.
4. **Read FW Info, 0xFCFE** (`_BCM_ReadFWInfo(uint8 infoType)`, step `initVSCmdReadFWInfoCurrentUHEModeCB`),
   sent with infoType 4. The reply must be status 0, then infoType 4, a byte (unused), and a value of **2**. Any other
   value logs "Bluetooth Controller in UHE mode", a wrong type logs "wrong infoType", and a non-zero status logs "VSC
   Read FW Info For Read UHE Mode failed". Each of them ends the init. **This is where it stopped**: wsmd answered
   Unknown HCI Command (status 1).
5. Lighthouse Control / Set Lighthouse Parameters (vendor commands): only for chipsets 14 to 19, so they are skipped
   for chipset 2.
6. The standard part: Read Stored Link Key (a failure is tolerated), Read Local Version, Read Local Supported
   Commands, Read BD_ADDR, Read Local (Extended) Features, LE Read Local Features, Set Event Mask (+ Page 2), LE Set
   Event Mask, Write Simple Pairing Mode, Write LE Host Supported, LE Read Buffer Size (v2 when it is supported), LE
   Read Maximum Data Length, LE Read Supported States, LE Read Filter Accept List Size, Read Buffer Size, LE Set Host
   Feature and LE Set Default Subrate (only when Supported Commands lists them), Host Buffer Size, Set Controller To
   Host Flow Control, Write Default Erroneous Data Reporting.

0xFCFE also appears in bluetoothd's "Command Disallowed" counter, among the opcodes that are not counted (with 0x0804,
0xFD4D and 0xFE06). Apple's own chips use other vendor sets (`srs_vsc.c` and `aci_vsc.c`, for example
`_SRS_ReadVerboseConfigVersionInfo` is 0xFDD0); they are not used for a Broadcom chipset.

**The fix.** wsmd answers 0xFCFE with type 4 as `00 04 01 02` (status 0, type 4, length 1, value 2 = normal mode)
and any other type as status 0 with an empty value. `tests/bus/wsm_bt_tests.cpp` (`test_macos_init`) replays the order
above for `bcm20702` and `apple` and requires status 0 at every step. The status line now ends its command part with
`(last: ...)`: the last 12 opcodes, oldest first. If an init stops again, the last opcode there is the step that
failed.

### Shipping BlueToolFixup, step by step

The aim is to do it the way WsmBus.kext ships: a prebuilt kext in the guest payload, put into OpenCore from inside the
Mac by `inject-kext.sh`, version-pinned, and off unless Bluetooth is.

1. **Prove it by hand on the dev VM first** (the steps above). Run `wsmg bluetooth diag` before and after. Do not ship
   anything until `bluetoothd` stays up with it.
2. **Pin the versions** in `packaging/qemu/wsm-bt/oc-kexts.lock`: BlueToolFixup **2.7.2** (the first release with
   `bluetoothd` patches for macOS 26, and the latest; `wsmg bluetooth install` refuses anything older) and Lilu
   **1.7.2**, both with the SHA-256 of their release zips, as verified on the dev VM (macOS 26.7.3). `wsmg bluetooth
   install` refuses a Lilu older than 1.5.4, BlueToolFixup's minimum. Every later build verifies it, and a version
   bump repeats step 1. From BrcmPatchRAM's zip only `BlueToolFixup.kext` is used: not BrcmPatchRAM3 or
   BrcmFirmwareData (no firmware to upload), and **not BrcmBluetoothInjector**, which must not be combined with
   BlueToolFixup on macOS 12+.
3. **Build the payload with them**: put `BlueToolFixup.kext` (and `Lilu.kext`) into the `--prebuilt` directory of
   `scripts/build-guest-bundle.py`, so they ship as `bin/` next to `bin/WsmBus.kext`. `wsm-bt-opencore.sh`
   and `wsm-bt-diag.sh` are in the payload already, behind `wsmg bluetooth` (AGENTS.md: everything in the Mac goes through
   wsmg).
4. **Install from inside the Mac**: `wsmg bluetooth install [--boardid]` (no folder: the payload's `bin/`). Later
   the host can call it after `wsmg install` when `bluetooth.mode=virtual`, as it does `wsmg memory kext install`. It
   runs the payload's `wsm-bt-opencore.sh` as root (`sudo -n`), which:
   - backs up `config.plist`;
   - adds Lilu through `inject-kext.sh`, but only if OpenCore has no Lilu (the reims-ctl image may already carry
     one, which is kept untouched);
   - appends BlueToolFixup **after** Lilu (OpenCore loads Kernel > Add in order, and plug-ins come after Lilu);
   - writes `bluetoothExternalDongleFailed` = `00` and `bluetoothInternalControllerInfo` = 14 zero bytes under
     `NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82`, and lists both under `NVRAM > Delete`, so that OpenCore
     sets them at every boot (OpenCore Legacy Patcher's recipe for third-party Bluetooth);
   - with `--boardid`, adds `-btlfxboardid` to boot-args.

   `wsmg bluetooth status` shows all of it. `wsmg bluetooth remove` undoes all of it: it removes a Lilu only if
   `inject-kext.sh` added it (the `com.wsm.dev` comment).
5. **Why not the OpenCore config builder**: the image is built by reims-ctl (`update-opencore`), which takes no
   kexts from WSM. So WSM injects from inside the Mac, as it does for WsmBus.kext. The consequence: **a reims-ctl
   `update-opencore` rebuild drops the entries**, and `wsmg bluetooth install` has to run again afterwards (as
   `wsmg memory kext install` does). Making reims-ctl take an "extra kexts" list would end that, but it is
   reims-ctl's change to make.
6. **SIP and signatures**:
   - OpenCore injects kexts into the kernel collection at boot. They need no Developer ID signature, no
     notarization, no approval in System Settings, and **SIP stays on** (`csr-active-config` is not touched).
   - Lilu patches `bluetoothd` and BlueTool **in memory**, through the kernel's code-signing page validation. No file
     on the sealed system volume changes, so the seal holds and macOS updates install normally.
   - The SMBIOS (iMac20,1) stays. `ExtendBTFeatureFlags`, which OpenCore Legacy Patcher also sets, only matters for
     Continuity features the VM cannot have, so it is not needed.
7. **Rollback**:
   - `-btlfxoff` in boot-args turns BlueToolFixup off; `-liluoff` turns Lilu and all its plug-ins off. Either can
     be typed at the OpenCore picker if the Mac does not boot.
   - `wsmg bluetooth remove`, or the `config.plist` backup, undoes everything.
   - With Bluetooth set to `off`, `wsmg trim` disables `bluetoothd` again. It keeps `bluetoothd` only while a USB
     Bluetooth controller is attached.
8. **Licences**: BlueToolFixup is **GPL-2.0**. Shipping its binary means shipping or offering the matching source
   (the BrcmPatchRAM tag), with `LICENSES/third-party/GPL-2.0.txt`, which is already there for QEMU. Lilu is
   BSD-3-Clause: its licence text goes into `LICENSES/third-party/` when it ships.
9. **macOS updates**: BlueToolFixup's patches are byte patterns in `bluetoothd`. A macOS update can stop them
   matching, and the Mac then behaves as without them (`bluetoothd` exits again; no panic from the patch itself).
   Check each new macOS on the dev VM, and move the lock file to the BrcmPatchRAM release that supports it.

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
| Bluetooth | `devices/bluetooth/` (`hci.hpp`, `hci_controller.hpp`, `att_server.hpp`, `ble_backend.hpp`, `bt_link.hpp`, `wsm_bt_link.h`, `bt_config.hpp`), `src/devices/bt_host.cpp`, `src/devices/bt_winrt.cpp`, `packaging/qemu/wsm-bt/` (`wsm-bt.c`, `btusb_core.*`), `packaging/qemu/check/check-devices.sh` | macOS's own stack; `wsmg bluetooth` (`src/wsm-guest/agent/wsm-bt-diag.sh`, `wsm-bt-opencore.sh`; `packaging/qemu/wsm-bt/oc-kexts.lock`); `wsm-trim.sh` keeps `bluetoothd` with a controller | `wsm_bt_tests` (controller, ATT, L2CAP, Broadcom vendor commands), `wsm_bt_guest_tests` (USB side, DFU, rings), `wsm_device_settings_tests`, `tests/guest/test-bt-opencore.sh`, `test-wsmg.sh` |

Run: `sh tests/bus/run.sh` (gcc + ASan/UBSan; `CC=clang CXX=clang++` also works but skips two suites, because the
shared `mini_json.hpp` does not build with clang and libstdc++ 13). The Windows CMake build adds every suite as a
CTest test.
