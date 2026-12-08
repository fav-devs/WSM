# Per-window capture (design note, draft)

Status: guest helper `src/wsm-guest-agent/wsm_winshot.m` written, **not yet compiled or run** (no macOS
toolchain on the Windows dev box). Host-side integration not started.

## Problem

`WindowStreamer::capture_loop` (`src/wsm-runtime/src/window_streamer.cpp`) crops every window out of one
shared framebuffer (VNC `fb_` or a QMP screendump). Where another window overlaps, those pixels belong to
the other app. The code masks them (`cover` rects, `clean[wid]` memory, `settled` = 250 ms after the
stacking signature changes, ~`:1488-1575`). The masking depends on a window list that lags the pixels, so
gaps show another window's content.

## Replacement: pull one window's own pixels

`wsm_winshot` captures a window by id with `CGWindowListCreateImage(kCGWindowListOptionIncludingWindow)`
(resolved through `dlsym`; obsoleted in the macOS 15 SDK) or ScreenCaptureKit
(`SCScreenshotManager` + `SCContentFilter initWithDesktopIndependentWindow:`). Both return only that window,
regardless of what is stacked above it. Both need Screen Recording permission.

### Transport

Keep the existing SSH channel (`guest_exec`/`spawn`, `ssh_base()`). Run one long-lived process:

    ssh wsm@127.0.0.1 /usr/local/bin/wsm_winshot stream 101,102,103 --interval 33

Stdout carries only binary frames (32-byte header + BGRA payload, see the top of `wsm_winshot.m`). The helper
hashes each window's pixels and **writes nothing when unchanged**, so an idle desktop costs no bandwidth.
`guest_exec` is line/text oriented (`on_line`), so a new binary reader is needed (read exactly 32 bytes,
then `payload`). Window ids come from the existing JXA poller, so the set must be re-sent when windows
appear or vanish: restart the stream process (cheap) or later add a stdin command channel.
A zero-size header means "cannot capture this window now".

Possible refinement: dirty rectangles. Phase 1 sends whole frames and keeps the existing row-diff
(`o.y0..y1`, `present_bgra_frame` partial upload) on the host.

### Host integration (later)

In `capture_loop`, if the winshot stream is live: for each received frame, build `Out{wid, pw, ph, ...}`
straight from the payload (already BGRA, skip the `bpp==3` swizzle), then run the existing tail:
alpha fix, `round_window_pixels`, row diff, `present_bgra_frame`. Deleted in that mode:
the `cover` computation, `clean`/`redo`/`settled` logic and the `changed_ms`/`prev.count` waits that exist
only to hide stale geometry. Sizes come from the frame, not from `g.w*sx`. The VNC/screendump path stays
for the menu-bar probing and as the fallback.

### Fallback

Run `wsm_winshot check` (exit 0 granted, 3 denied) at start and on a timer. Missing helper, denied
permission, or repeated zero-size frames for a visible window: use the old crop-and-mask path for that
window (or all windows), logged once to `window-stream.log`. No behaviour change when the feature is off.

### One-time Screen Recording grant

SIP is on, so `TCC.db` cannot be edited; the user must approve it once in
System Settings > Privacy & Security > Screen & System Audio Recording. TCC attributes the grant to the
responsible process, so the helper must run from the user's GUI (Aqua) session, not under `sshd`
(an ssh-launched process is denied). Plan options, to be validated in the live VM:

1. A LaunchAgent (`gui/<uid>`, `com.wsm.winshot`) runs a small resident helper in the Aqua session that
   serves frames; the SSH side talks to it over a local socket/FIFO. The grant is made once to that binary.
2. Wrap the helper in a minimal `.app` bundle with a stable bundle id and code signature (ad-hoc) so the
   grant survives rebuilds.
WSM detection: `wsm_winshot check --request` triggers the system prompt; the host runs the check, and while
it reports `denied` shows a one-line "grant Screen Recording to WSM Window Helper in the Mac" hint with the
fallback active. Open question: can the grant be done unattended during provisioning (`wsm-offline-setup.sh`)
under SIP? Not verified.

## Untested / open

- Compilation, capture, timings and permission behaviour of `wsm_winshot` in the guest.
- Whether ScreenCaptureKit returns occluded/other-Space windows and its latency compared with CG.
- Retina/pixel scale in the guest (VM screen scale vs `sx`, `sy`).
- Hash cost per tick for large windows (FNV-1a over every byte; may need sampling or dirty rects).
