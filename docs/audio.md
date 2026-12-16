# Audio: what is configured, what was measured, how to try the microphone

> **Update (branch `feature/wsm-bus`):** the recommended route for Mac sound and microphone is now **WSM Speakers / WSM
> Microphone**, a user-space HAL plug-in bridged to WASAPI over the WSM bus ([virtual-devices.md](virtual-devices.md#audio)).
> It does not depend on a virtio-sound driver in macOS (which [camera-mic.md](camera-mic.md) says does not exist),
> lets you choose the Windows devices, and opens the microphone only while a Mac app records. The virtio-sound
> configuration below is unchanged and still available (`vm.audio_input`); do not turn both microphones on.

Roadmap items 8 and 8b. Measured on the owner's PC with the installed QEMU (`qemu-system-x86_64.exe` 11.1.90 from
`runtime\reims-ctl\qemu\current`), without starting or touching the macOS VM: the checks below ran throwaway QEMU processes with no disk
(`-M q35 -accel tcg -S -display none -nodefaults`, `-qmp stdio`, then `quit`).

## Output (8): the arguments are right, what they give is one output-only card

The running VM's command line (read from `GET /api/vm/cmdline`) has:

```
-audiodev dsound,id=snd0 -device virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1
```

- `dsound` is available in this QEMU (`-audiodev help` lists `none dbus dsound wav`). It is the only real Windows backend.
- `info qtree` on a throwaway QEMU with the same device shows that `streams=1` gives `input-streams = 0`: **one stream, output only**.
  `streams=2` gives `input-streams = 1` (one output + one input); `streams=1,input-streams=1` gives a card with a single input stream and no output.
  So the existing configuration cannot capture anything, whatever the guest does.
- WSM also has a second audio path, independent of this card: `wsm_guest_agent` can push float PCM to the host, where `WasapiAudioBridge`
  plays it (`wsm audio-verify` checks the endpoint). Which of the two actually carries sound in a running macOS was not verified here: that needs the Mac
  (`system_profiler SPAudioDataType` and `ioreg -l | grep -i virtio` inside macOS show whether a VirtIO sound device is present and has a driver).
- Latency was not measured (no guest). `dsound` in QEMU mixes in ~10 ms buffers; with `timer-period` (microseconds) it can be tuned:
  `-audiodev dsound,id=snd0,timer-period=5000` is the first thing to try if sound is late or crackles. (This QEMU accepts `timer-period`, `latency` and `out.buffer-length` / `in.buffer-length` on `dsound`; whether they help was not measured.)

## Microphone (8b): the QEMU arguments to try

```
-audiodev dsound,id=snd1 -device virtio-sound-pci,id=audio1,audiodev=snd1,addr=0x8,streams=2,input-streams=1
```

Verified to be accepted by this QEMU and to create `streams = 2, input-streams = 1` (script and output in the section below). It is added as a **second**
sound card on its own PCI slot (`0x7` is the output card, `0x9` is the optional LAN card), so the working output is not replaced. macOS then lists two
sound devices; pick the new one as the input in System Settings > Sound > Input.

Implemented behind a setting, **off by default**: `runtime\config\audio-input` marker file, `GET/POST /api/settings/audio-input` (`on` / `off`), and the
microphone switch on the Manager's Devices section (Devices & Notifications). `RuntimeHost` adds the arguments to the extra-args string next to the LAN card's
(`set_audio_args_provider`), only at a cold start of macOS, and with the setting off the string is byte for byte what it was. Nothing is applied to a
running VM and nothing was changed in the owner's `vm.toml`. Pure pieces tested by `wsm_audio_input_tests`.

Windows side:
- QEMU's `dsound` backend opens capture lazily, when the guest starts recording. The host needs Settings > Privacy & security > Microphone > "Let
  desktop apps access your microphone" on. On this PC the global value is `Allow` (`HKCU\...\CapabilityAccessManager\ConsentStore\microphone`,
  value `Allow`); the endpoint reports it as `windows_consent` (`allowed`, `denied`, `unknown`) and the Manager warns when it is `denied`. There is no
  per-program prompt for desktop apps, so a denied global switch means silence, not a dialog.
- The default capture device is used (DirectSound has no selection). Choose it in Windows Sound settings; this PC lists several microphones
  and virtual ones (Oculus, AudioRelay), so check which one is the default before testing.

macOS side (untested, needs the Mac):
- An app that records triggers a TCC prompt (Microphone) the first time, per app; it cannot be pre-granted with SIP on (same situation as the
  Screen Recording grants in `windows-integration-roadmap.md`).
- Whether macOS has a driver for a VirtIO sound device in this configuration is not known. If `system_profiler SPAudioDataType` shows no new device
  after enabling the card, the VirtIO route is closed for the guest macOS version and the alternative is the guest agent path: capture on the host
  (WASAPI capture, the mirror image of `WasapiAudioBridge`), send PCM to the guest, and expose it to macOS through a virtual input device (a DriverKit/HAL
  plug-in such as BlackHole), which needs a signed driver the user approves.

How to test, in order: turn the setting on, restart macOS from the tray (not done by this work), then in macOS `system_profiler SPAudioDataType`,
System Settings > Sound > Input, record in Voice Memos; watch `logs\wsm-default-serial.log` and QEMU's stderr for `dsound` capture errors.

## The check that produced the numbers

`info qtree` of a throwaway QEMU (nothing to do with the owner's VM), driven by a small Python script over `-qmp stdio`:

| device arguments | result |
|---|---|
| `...,streams=1` (current) | `streams = 1`, `input-streams = 0` |
| `...,streams=2` | `streams = 2`, `input-streams = 1` |
| `...,streams=2,input-streams=1` | `streams = 2`, `input-streams = 1` |
| `...,streams=1,input-streams=1` | `streams = 1`, `input-streams = 1` |

## See also

`docs/camera-mic.md` (feasibility study by another branch) argues that macOS has no in-box virtio-sound driver. This page does not contradict it: it only
shows the host side is correct (a card with an input stream exists and the arguments parse) and flags the guest driver as the open question. If the driver
is indeed missing, the second card does nothing and the routes in that study (USB passthrough of a webcam or headset, or a signed CoreAudio plug-in fed from
the host) are the ones to use. Its note that the Windows microphone consent "is not wired yet" is out of date: `GET /api/settings/audio-input` reports it.
