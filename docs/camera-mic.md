# Camera and microphone for macOS: feasibility study

Status: study only, plus one small reversible tool (`wsm usb list|attach|detach`, and webcams shown in the USB list). Nothing here
was run against a webcam; "Verified" below means read in this repo's code, everything else is stated as expected behaviour or risk.
Context: QEMU 11 on Windows with WHPX, macOS guest, `usb-kbd`, `usb-tablet` on `xhci.0`, `virtio-sound-pci` with one stream
(`vm_manager.cpp`), experimental USB passthrough already in the daemon (`/api/usb/*`, `usb_passthrough.hpp`).

## Camera

### Option A: USB passthrough of a UVC webcam (`usb-host`)  - recommended first step

* Mechanism: QMP `device_add driver=usb-host bus=xhci.0 vendorid=.. productid=..` (what `/api/usb/attach` already does for iPhones
  and Bluetooth adapters). QEMU uses libusb; the macOS guest sees a real USB Video Class device and its built-in UVC driver does the rest.
* Windows driver: libusb needs a libusb-capable driver bound to the device. Either replace the camera's driver with WinUSB or libusbK
  (Zadig; per device, needs admin, the camera then disappears from Windows apps and Teams/Zoom until restored), or install UsbDk, which
  filters instead of replacing. WSM's code already asks libusb for the UsbDk backend when present (see comment in `usb_passthrough.hpp`),
  so UsbDk is the less invasive route and the one this tool assumes.
* The camera is exclusive: while attached, Windows cannot use it. Detach (`wsm usb detach <n>`) or stopping the VM returns it
  (a replug may be needed if the driver was replaced).
* Composite devices: most webcams also expose a microphone as a USB Audio Class interface. Passing the whole device gives macOS the
  camera and the mic together, which makes this the only path to a working mic that needs no macOS driver work.
* Risks, none measured: isochronous USB transfers through libusb's WinUSB backend (works for libusb itself; QEMU's `usb-host` isochronous
  path is less exercised on Windows than on Linux), CPU cost of emulated xHCI for uncompressed YUY2 at 720p/30 (about 27 MB/s; MJPEG
  cameras are about 10 times lighter, so prefer cameras with MJPEG), and whether macOS 26 enumerates the camera behind QEMU's xHCI
  (reports exist of UVC webcams working in macOS VMs, not for this exact stack).
* macOS side: each app needs the camera TCC grant (a per-app prompt the user answers inside the Mac window; it cannot be pre-granted with SIP on).
* What this repo now does: `GET /api/usb/devices?video=1` also lists USB video devices (class 0x0E, or the 0xEF/2/1 association descriptor
  used by composite webcams, `kind:"camera"`); `POST /api/usb/attach?video=1` accepts them; `wsm usb list|attach <n>|detach <n>`
  wraps both. Default behaviour (no `video=1`) is unchanged.
* Manual test plan (needs the Mac running and a spare webcam): install UsbDk, `wsm usb list`, `wsm usb attach <n>`, in the Mac open
  Photo Booth or FaceTime and grant camera access; then `wsm usb detach <n>` and confirm Windows' Camera app sees it again. Watch
  `qemu` CPU in Task Manager during preview.

### Option B: a virtual camera fed over the network

* Windows side: capture a camera (Media Foundation / the Windows Camera Frame Server, so Windows can keep using it) and serve MJPEG over a TCP
  port forwarded into the guest (the guest already reaches the host at 10.0.2.2; WSM runs a WebDAV server and a winshot channel the same way).
  This part is simple (a few hundred lines) and keeps the camera shared with Windows.
* macOS side: the only supported way to present a camera to every app is a **CoreMediaIO Camera Extension** (a system extension, macOS 12.3+;
  the old DAL plug-ins are no longer loaded by Apple's frameworks). Installing one needs `com.apple.developer.system-extension.install`,
  a Developer ID (or development) signature and the user's approval in System Settings > Privacy & Security; WSM's guest uses a self-signed
  identity with SIP on, which does not satisfy that. Developer mode (`systemextensionsctl developer on`) needs SIP off. So B is blocked on
  an Apple Developer ID signed helper app (a paid account) and a notarised build. Per-app TCC camera prompts still apply.
* Verdict: feasible only with signing; do after A, and only if USB passthrough proves unusable (for example, laptops whose built-in camera is
  not USB-attachable or must stay available to Windows). Not started.

## Microphone

* virtio-sound input: QEMU's `virtio-sound-pci` supports capture and the dsound audiodev can capture (`-audiodev dsound,id=snd0,in.*`, a second
  stream). The open question is the guest: **macOS has no in-box virtio-sound driver**; this repo does not show one (check whether the
  existing playback path works; `wsm audio-verify` only tests the Windows WASAPI endpoint). Without a guest driver there is no microphone,
  whatever the host exposes. Writing a signed driver is out of scope; this is a reason to prefer a path macOS already understands.
* Options macOS does understand: (1) USB passthrough of a USB headset or of the webcam's own mic (Option A, works with the built-in USB Audio
  class driver; QEMU's emulated `usb-audio` is playback only so it does not help); (2) a CoreAudio AudioServerPlugIn fed over the network
  from the host (same signing story as Option B, plus `coreaudiod` only loads plug-ins with a valid signature).
* Windows side: capture needs Settings > Privacy & security > Microphone to allow desktop apps. For unpackaged apps there is no per-app
  prompt, so a blocked state is silent; it can be read from `HKCU\Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\microphone`
  (`Value` = `Allow`/`Deny`) and shown in the Manager before turning the feature on. Not wired yet.
* macOS side: per-app microphone TCC prompt, answered by the user in the Mac window.

## Recommendation

1. Ship Option A as "experimental, advanced" (done here: CLI plus list support). Gives camera and, for webcams with a mic, the mic.
2. Do not promise a microphone-only feature until a guest audio input path is chosen (USB device, or a signed AudioServerPlugIn).
3. Option B only after the project has an Apple signing identity.

## Manager

Settings > Camera and microphone says it is not available yet, that a USB webcam can be handed to the Mac (experimental), and points here.
