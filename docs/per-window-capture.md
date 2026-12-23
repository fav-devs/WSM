# Per-window capture (design note)

Status: guest helper `src/wsm-guest-agent/wsm_winshot.m` verified in the live guest (macOS 26.7.3):
`png [--sck]`, `stream` and `serve` over an ssh tunnel work and return only the requested window's
own pixels even when it is covered. Protocol v2 (changed-row frames, memcmp change detection, raw pixel access)
and the host client (`winshot_client.cpp`, opt-in `WSM_WINSHOT=1`) are written, built and unit-tested on
Windows (frame decoder only) but **not yet tested live**.

Measured in the guest before v2 (1100x780, median of 30): CG capture 18.7 ms + BGRA conversion and full FNV
hash 34.2 ms = 52.9 ms; SCK 42.6 + 17.4 = 60.0 ms. v2 removes the redraw (the captured BGRA store is read
directly, `--draw` restores the old behaviour) and replaces the hash by a per-row memcmp against the last
frame sent. Target: under ~25 ms per cycle on CG. Not yet re-measured.

## Problem

`WindowStreamer::capture_loop` crops every window out of one shared framebuffer (VNC `fb_` or screendump).
Where windows overlap, the pixels belong to the window on top. The code masks them (`cover` rects,
`clean[wid]`, `settled` = 250 ms after the stack changes) but depends on a window list that lags the pixels.

## Facts established in the guest

- `CGWindowListCopyWindowInfo` needs no permission. Capturing does (Screen Recording, TCC).
- The grant only applies to processes started by launchd **in the Aqua session** (a LaunchAgent). The same
  binary over `ssh`, or via `launchctl asuser`, reports `denied`. So frames cannot come over ssh stdout.
- `CGWindowListCreateImage` is obsoleted in the macOS 15 SDK; the helper resolves it with `dlsym`.
  ScreenCaptureKit (`--sck`) gives near-identical output.
- SIP is on: `TCC.db` cannot be edited; the grant is made once in System Settings.

## Design

### Guest: `wsm_winshot serve` as a LaunchAgent

`com.wsm.winshot` (`src/wsm-guest-agent/com.wsm.winshot.plist`, installed to
`~wsm/Library/LaunchAgents/`, `RunAtLoad` + `KeepAlive`, `LimitLoadToSessionType=Aqua`) runs
`wsm_winshot serve --port 4445` and listens on 127.0.0.1:4445 in the guest.
Protocol (details in the header comment of `wsm_winshot.m` and `winshot_protocol.hpp`): text commands in
(`SUB <wids> [ms]`, `UNSUB`, `FULL`, `PROTO 2`, `PING`; also `TYPE`, `DISPLAY`/`MODES` and
`PLACE <wid> <x> <y> <w> <h>`, which sets a window's frame through Accessibility, see
[window-resize.md](window-resize.md)), and the traffic-light pair `CHROME <wid>` (the three buttons' AX rects and whether the window is active) / `WINBTN <wid> close|min|zoom|restore` (AXPress, or AXMinimized off), announced by `winbtn=1` in HELLO; see [window-mode-path.md](window-mode-path.md) Q3), 32-byte-header binary BGRA frames out, plus control frames
(`HELLO v<1|2> perm=granted|denied backend=... ax=granted|denied`, `PLACED ...`, `ERR ...`). Each window is compared (row memcmp)
with the last frame sent and only sent when it changed. v1 (default) sends whole frames; after `PROTO 2` the
server sends only the changed row band as a format-2 frame (header + `x,y,w,h` + rows). The first frame, a
size change and anything after `FULL` are whole frames, so the client always has a base. One client at a
time. A v1 client keeps working unchanged.

### Host: `WinshotClient` (`src/wsm-runtime/src/winshot_client.cpp`)

1. `ssh -N -L 127.0.0.1:<free port>:127.0.0.1:4445 wsm@127.0.0.1` (same ssh options/key/port as
   `ssh_base()`, via `ssh_tunnel_command`). Owned child process, restarted on failure.
2. TCP to the local end, wait for `HELLO`. `usable()` = connected and `perm=granted`.
3. `apply_window_list` calls `set_windows()` with the app-layer window ids; the client sends `SUB` when the
   set changes, re-sends `FULL`+`SUB` on every (re)connect or grant change.
4. A receive thread stores the newest frame per window and kicks `capture_loop` (`cap_kick_`).
5. In `capture_loop`, per window: if `serving(wid)` (valid frame received, session healthy) the frame is
   taken with `take()` (nothing new -> nothing to do) and goes straight into the existing tail (alpha,
   `round_window_pixels`, row diff, `present_bgra_frame`). The crop-and-mask block (`cover`, `clean`, `redo`,
   `settled`, geometry waits) is skipped for that window.

Robustness: the receive path is an incremental decoder (`winshot_protocol.hpp`, unit test
`wsm_winshot_protocol_tests`) that handles fragmented reads, validates headers before waiting for bodies,
caps frames at 64 MB / 16384 px and drops the connection on any inconsistency. Reconnect uses 1 s -> 15 s
backoff (reset after a HELLO); the tunnel is restarted every attempt on a fresh free port (a taken port makes
ssh exit via `ExitOnForwardFailure`, a foreign listener fails the magic check). `stop()` interrupts connect,
recv and backoff waits. If a partial frame arrives without its base the client asks for `FULL`.
Memory: the decoder buffer (reused) + one picture per subscribed window + one copy per presented frame.

### Fallback (per window, automatic)

Windows without a valid winshot frame - helper not running, tunnel down, `perm=denied`, window not yet
delivered, zero-size "cannot capture" frame, menus/popups (layer >= 20, not subscribed) - use the old
crop-and-mask path unchanged. Connection loss kicks the capture loop so the fallback starts immediately.
With `WSM_WINSHOT` unset nothing changes. The VNC/screendump frame is still needed for menu-bar probing
and the fallback.

Env: `WSM_WINSHOT=1` enable, `WSM_WINSHOT_PORT` (guest port, default 4445), `WSM_WINSHOT_INTERVAL` (ms per
poll, default 33, clamp 10..2000). Log lines go to `logs\window-stream.log` (`winshot: ...`).
`WSM_MATCH_MONITOR=0`: do not grow the Mac screen to the largest monitor in window mode (`DISPLAY`, see
[window-resize.md](window-resize.md)).

### How to tell winshot from fallback (WSM_WINSHOT=1)

`logs\window-stream.log` gets `winshot: HELLO v2 perm=granted backend=cg` on connect, `winshot: connection lost,
retrying` on drops, and every ~10 s while frames flow
`winshot: usable=1 windows=N serving=M full=F partial=P used=U MB=...`. `serving < windows` means some
windows are on the crop fallback; `used` counts frames taken by the capture loop (rises while windows change).
`usable=0` = tunnel/helper down or permission denied (everything on the fallback).

### Signing recipe (reported working in the guest; stable TCC identity)

A self-signed identity in a dedicated, unlocked keychain works over ssh (`security import` into the login keychain
fails with "User interaction is not allowed"; trusting the cert in the System keychain needs GUI auth and is not
needed to sign by sha1). Roughly: create keychain `~/Library/Keychains/wsmsign.keychain-db`, unlock it, generate a
code-signing certificate "WSM Dev Signing", import key+cert, then
`codesign --force -s <cert sha1> -i com.wsm.winshot --keychain <that keychain> ~/bin/wsm_winshot`.
The resulting designated requirement is `identifier "com.wsm.winshot" and certificate leaf = H"<sha1>"`, so rebuilds
keep the grant. Switching from an ad-hoc signature needs `sudo tccutil reset ScreenCapture` once. (Exact
commands were run by the tester, not by this repo; document them in the provisioning script when it is written.)

### TCC identity (open decision)

TCC ties the grant to the binary's path + code signature. Ad-hoc/linker-signed binaries have a cdhash
requirement, so **every rebuild loses the grant**. Options:
1. Sign with a stable self-signed certificate created once in the guest (designated requirement =
   identifier + certificate hash; survives rebuilds). Needs `security`/`codesign` in the guest (CLT has them).
2. Wrap in a minimal `WsmWinshot.app` with a fixed bundle id and sign it the same way (best for the
   Settings UI: shows a proper name/icon).
3. Do nothing: re-grant after each helper update (only acceptable for development).
Proposal: option 2 with a self-signed identity generated at provisioning. Not implemented.

### Open risks

- macOS 26 shows "<app> is requesting to bypass the system private window picker and directly access your
  screen and audio" for the legacy CG path (seen with a test binary; not yet confirmed for `wsm_winshot`).
  Whether `--sck` avoids it is untested; (the backend switches `--cg`, `--sck` and `BACKEND` have since been removed: serve is the persistent SCStream with a per-window CG fallback).
  The OS may also re-ask periodically.
- Transient system windows appear in `list` (e.g. `universalAccessAuthWarn`); the JXA poller's skip list
  already filters them for the host path.
- Full-frame sends: a moving window costs width*height*4 bytes per frame through ssh (CPU for encryption).
  Dirty rectangles or compression (LZ4/zstd) are the next step if `bench` shows it is needed.
- Per-frame cost of hashing every byte (FNV-1a) - `bench` reports it separately.

### One-time Screen Recording grant (optional automation)

Detection: `HELLO ... perm=denied` (also `wsm_winshot check`); WSM shows a hint and runs on the fallback.
Guidance: `open "x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"` in the guest.
Automation is feasible (WSM knows the guest password and already injects keystrokes over QMP: open the pane,
toggle, type the password) but is out of scope for now.

## Geometry assumptions (checked in the code)

With per-window frames nothing relies on "Windows geometry == Mac geometry":
- Mouse input is mapped as `guest window origin + client coordinates` (`on_mouse_move`/`queue_abs` use `g.x + ev.x`),
  not through the Windows window position, so moving a Windows-side window does not move the Mac window and input
  stays correct. The per-app offset (`pid_offset_`) is only used to place the Windows window (`sync_host_window`).
- A new frame size goes through `present_bgra_frame` -> `ensure_swapchain(width, height)`; a size change forces a
  whole-frame present (`o.full`), so there is no stretched or stale partial update. Resize from a Windows edge
  (`on_resize_drag`) still drags the same edge of the Mac window; the Mac window bounds then change, the Windows window
  bounds follow (`create_or_update_window`) and winshot frames arrive at the new size.
- Not verified live: the in-between frames while a resize drag is in flight (frame size and Windows client size
  differ for a moment).

## Text input (Unicode, IME)

`VK_PACKET` key events (SendInput with `KEYEVENTF_UNICODE`, used by on-screen keyboards, `type_text` tools, emoji
pickers) and IME results were dropped because `vk_to_qcode` has no mapping for them. The compositor now:
- treats `VK_PACKET` key messages as non-keys and remembers a `VK_PACKET` key-down;
- turns the `WM_CHAR` that follows it into `on_text(window_id, utf8)` (surrogate pairs joined);
- ignores the `WM_CHAR`s that ordinary physical keys produce (those keys are already sent as key events).

Input methods (Pinyin, Kana, Hangul) are **macOS's**, not Windows' (from WSM 0.2.9; `wsm/ime_keys.hpp`, app windows and the
Mac desktop window): a Windows input method kept every key to compose its own text, so WSM's windows have none
(`ImmAssociateContext(hwnd, nullptr)`), the keys go to macOS and its own input source composes. Turn one on in the Mac's
System Settings > Keyboard. A key an input method takes anyway (`VK_PROCESSKEY`) is sent by its scan code.

`WindowStreamer::on_text` (`wsm/text_input.hpp`, unit tested by `wsm_text_input_tests`): (a) if every character is typeable
on a US layout (letters, digits, punctuation, space, Enter, Tab, with Shift as needed) it sends the same QMP key events as
real key presses; (b) otherwise the whole run is sent through the helper as `TYPE <base64 utf8>`, which injects Unicode key
events with `CGEventKeyboardSetUnicodeString` into the frontmost app (so ordering stays correct; mixing the two paths
could reorder characters). (b) needs the **Accessibility** permission for `wsm_winshot` (a second one-time grant, see the
roadmap; `HELLO ... ax=granted|denied`, `wsm_winshot check --request` shows the prompt). Without the helper or the
grant the US-typeable characters are still typed and the rest is dropped (one line in `window-stream.log`).
Known gaps: Caps Lock is not considered; letters on non-US layouts still map as US keys (punctuation keys are
sent by their place on the keyboard, so they match the same layout in macOS); AltGr is forwarded
as Option (existing behaviour); dead keys are macOS's. Untested live: the compositor change and
the helper's `TYPE` (written, not run).

## `--sckstream` (persistent ScreenCaptureKit stream per window) - prototype

Why: the guest's `replayd` (the system screen-capture service) gained ~26-30 Mach ports per second (about 87,000 seen)
while the helper polled with either `CGWindowListCreateImage` or `SCScreenshotManager`, and stayed flat when the helper
was stopped; each poll creates and tears down capture objects. A long-lived `SCStream` per window is created once, and
the system pushes a frame only when the window's content changes (idle frames are skipped via
`SCStreamFrameInfoStatus`), so an unchanged window costs nothing.
Implementation (`StreamCap` in `wsm_winshot.m`): `SCStream` + `initWithDesktopIndependentWindow`, BGRA, `queueDepth 3`,
`minimumFrameInterval` from the SUB interval; the output handler keeps the newest complete frame (tight BGRA); the pump
diffs it (same memcmp row-band detection) and sends the same v2 frames. Stream configuration follows the window size
(checked 4 times a second from the window list; SCK would otherwise scale the content). Streams are created on first
use, stopped when a window is unsubscribed or the client disconnects. It is now the only serving backend (the `bench`, `hwprobe` and `scprobe` probes and the `--cg`/`--sck`/`--sckstream` switches were removed in the
window-mode cleanup; their numbers are in window-mode-resize.md s5). To watch replayd: `top -l 1 -pid $(pgrep -x replayd) -stats pid,command,ports,cpu`
repeatedly (or `sudo lsmp -p $(pgrep -x replayd) | wc -l`) with a subscribed window.
**Not tested at all** (no macOS here, never compiled): window lifecycle (stream stops when the window closes, ids
that change), `updateConfiguration` on resize, dirty rectangles (not used yet; the helper still diffs), behaviour with
windows on other Spaces/minimised, and whether `SCStream` triggers the macOS 26 permission prompt.
