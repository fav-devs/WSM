# Virtual devices: Windows keeps the hardware, the Mac gets native-feeling devices

Status: **implemented, tested on Linux only.** Nothing here has run on a Mac or on Windows yet. No Mac and no Windows
machine were available, and the owner's Mac must not be touched. The pure parts (rings, protocol, resampler, drift
control, camera formats, HID descriptors, input policy, the USB state machine, settings and the Wsmfile section) have
unit tests that run on Linux. The Windows code compiles with mingw `-Werror`. The macOS code passes a syntax check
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
| A spare USB device (Bluetooth dongle...) | the real device | dedicated flow: `usb-host` via UsbDk, with guard rails | none | per device |
| Wi-Fi | nothing (cosmetic status only) | bus STATUS JSON | no consumer yet | off |
| Window pictures (window mode) | nothing new: the same windows, without the ssh tunnel | bus WINDOW ← `wsm-winbus` ← `wsm_winshot` ([window-bus.md](window-bus.md)) | `wsm-winbus` LaunchAgent (`wsmg agents enable winbus`) | announced when the bus is up; used when the agent runs |

Settings: the Manager's **Devices** page, `wsm.toml` [`[devices]`](wsmfile.md#devices), or
`GET/POST /api/settings/devices` (stored in `runtime\config\devices.json`). Audio, camera and Wi-Fi status apply at
the next macOS start, because they are QEMU devices added at cold boot. Input rules and USB choices apply at once.
wsmd adds `-device wsm-bus-pci` / `-device wsm-uvc` only when the installed QEMU lists them (`-device help`), so a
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

There is **no raw HCI passthrough**. The Bluetooth controller is either Windows's or the Mac's, never both.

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

### BLE bridge (study only; not implemented)

Idea: Windows keeps its Bluetooth radio. WinRT (`Windows.Devices.Bluetooth`, `GattSession`) talks to BLE peripherals
such as heart-rate straps, sensors, buttons and some keyboards. The Mac would get a virtual BLE controller.

**Feasibility:**

- **Low for "native" Bluetooth.** macOS's Bluetooth stack (bluetoothd) only drives real HCI controllers over USB or
  UART. Emulating an HCI controller means a virtual USB Bluetooth dongle in QEMU that speaks HCI, plus a host that
  translates HCI LE commands (scan, connect, ATT PDUs) into WinRT calls.
  - That is a full LE link-layer emulation: connection parameters, pairing/SMP state and bonding keys, with
    Windows's pairing UI in the middle.
  - Months of work, with fragile timing.
- **Practical alternative: an app-level bridge.** A Mac library or agent exposes "WSM BLE" GATT objects (scan
  results, connect, read/write/notify) fed over a bus channel. Apps would have to use it instead of CoreBluetooth,
  which is useful only for WSM's own tools.

Protocol sketch (class `WSMBUS_CLASS_BLE` = 6 is reserved in `wsm_bus_devices.h`; one channel, little-endian frames,
`handle` = Windows-side connection id):

| Frame | Direction | Payload |
|---|---|---|
| `BLE_SCAN {on, filter_uuids[]}` | g→h | start/stop advertisement watching |
| `BLE_ADV {addr, rssi, name, uuids[], mfg_data}` | h→g | one advertisement (rate-limited) |
| `BLE_CONNECT {addr}` / `BLE_CONNECTED {handle, status}` | g→h / h→g | GattSession open (Windows pairs if needed, with its own UI) |
| `BLE_DISCOVER {handle}` / `BLE_SERVICES {handle, [{svc_uuid, [{chr_uuid, props, attr_handle}]}]}` | g→h / h→g | GATT database |
| `BLE_READ`, `BLE_WRITE {attr_handle, data, with_response}` / `BLE_RESULT {status, data}` | both | ATT read/write |
| `BLE_SUBSCRIBE {attr_handle, on}` / `BLE_NOTIFY {attr_handle, data}` | g→h / h→g | notifications and indications |
| `BLE_DISCONNECT {handle}` / `BLE_DISCONNECTED {handle, reason}` | both | |

**What cannot work, whatever is built:**

- **Continuity** (Handoff, Universal Clipboard, Unlock with Apple Watch, iPhone Mirroring), **AirDrop** and
  **Sidecar** need Apple's Bluetooth + Wi-Fi (AWDL) stack on Apple-supported radios, with the Mac's identity in
  iCloud. Neither a BLE bridge nor a passed-through dongle provides AWDL.
- **A2DP / HFP audio** (Bluetooth headphones) is Bluetooth Classic, not LE. Leave the headphones paired with Windows:
  WSM Speakers/Microphone already route the Mac's sound to them.
- **A dedicated USB Bluetooth dongle** (the flow above) gives the Mac a real controller. Only Broadcom chips with
  Apple-supported firmware work natively.
  - Most cheap dongles are Realtek or CSR and are not driven by macOS 12+.
  - Continuity still fails on them (no AWDL Wi-Fi).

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
| QEMU with `wsm-bus-pci` + `wsm-uvc` | `packaging/qemu/virtio-fs-wsm/0-rebuild-all.sh` (calls `packaging/qemu/wsm-bus/add-to-tree.sh` and `packaging/qemu/wsm-uvc/add-to-tree.sh`) | replace the QEMU in `runtime\reims-ctl\qemu\current` (keep the old one) |
| WsmBus.kext, libwsmbus, wsmbusctl | `src/wsm-guest-agent/bus/kext/build.sh [ssh-host]` (fails on any non-public KPI import) | `inject-kext.sh WsmBus.kext` (an OpenCore Kernel > Add entry; remove it to uninstall) |
| WSM Audio plug-in | `src/wsm-guest-agent/audio/build.sh [ssh-host]` (signed with "WSM Dev Signing" if the VM has it, ad hoc otherwise) | `sudo sh install.sh WSMAudio.driver.tgz` in the guest; `--remove` to undo |
| WSM Camera.app (extension route only) | `src/wsm-guest-agent/camera/extension/build.sh [ssh-host]` | open the app once, allow the extension (SIP off or Developer ID) |
| wsmd, CLI, Manager | the normal Windows CMake / MSBuild builds (`wsm-devices` static library) | the usual installer |

## First-run test plan (disposable dev VM only)

Use a **throwaway macOS VM** (a copy of the dev VM's disk, or a restore point taken just before). Never use the
owner's daily Mac or daily WSM VM. Stop at the first failure and collect `logs\runtime.log`, `wsmbusctl info`, and
`log show --last 5m --predicate 'sender CONTAINS "WsmBus" OR subsystem CONTAINS "com.wsm"'` from the guest.

1. **QEMU.**
   - Rebuild with both devices.
   - `qemu-system-x86_64 -device help | findstr wsm` lists `wsm-bus-pci` and `wsm-uvc`.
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
7. **Wi-Fi status.** Turn it on, then check the STATUS channel with `wsmbusctl list`. The SSID may be hidden by
   Windows location privacy.
8. **Rollback.** Turn every device off and cold-start: the QEMU command line has no `wsm-` devices. Remove WsmBus.kext's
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

Run: `sh tests/bus/run.sh` (gcc + ASan/UBSan; `CC=clang CXX=clang++` also works but skips two suites, because the
shared `mini_json.hpp` does not build with clang and libstdc++ 13). The Windows CMake build adds every suite as a
CTest test.
