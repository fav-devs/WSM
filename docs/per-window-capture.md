# Per-window capture (design note)

Status: guest helper `src/wsm-guest-agent/wsm_winshot.m` compiled and verified in the live guest
(macOS 26.7.3): `png --cg/--sck` and `stream` return only the requested window's own pixels even when it is
covered. `serve`/`bench` and the host client (`winshot_client.cpp`, opt-in `WSM_WINSHOT=1`) are written but
**not yet tested live**.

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
`wsm_winshot serve --port 4445 --cg` and listens on 127.0.0.1:4445 in the guest.
Protocol (details in the header comment of `wsm_winshot.m`): text commands in (`SUB <wids> [ms]`, `UNSUB`,
`FULL`, `BACKEND cg|sck`, `PING`), 32-byte-header binary BGRA frames out, plus control frames
(`HELLO v1 perm=granted|denied backend=...`). Each window is hashed every tick and only sent when its pixels
changed. One client at a time.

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

### Fallback (per window, automatic)

Windows without a valid winshot frame - helper not running, tunnel down, `perm=denied`, window not yet
delivered, zero-size "cannot capture" frame, menus/popups (layer >= 20, not subscribed) - use the old
crop-and-mask path unchanged. Connection loss kicks the capture loop so the fallback starts immediately.
With `WSM_WINSHOT` unset nothing changes. The VNC/screendump frame is still needed for menu-bar probing
and the fallback.

Env: `WSM_WINSHOT=1` enable, `WSM_WINSHOT_PORT` (guest port, default 4445), `WSM_WINSHOT_INTERVAL` (ms per
poll, default 33, clamp 10..2000). Log lines go to `logs\window-stream.log` (`winshot: ...`).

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
  Whether `--sck` avoids it is untested; if so make `--sck` the default (`BACKEND sck`, or the plist flag).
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
