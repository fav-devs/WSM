# Mac Desktop mode

The whole macOS desktop (menu bar, Dock, Finder, every window) in **one Windows window**, optionally true
fullscreen, as an alternative to the per-app windows ("rootless" mode). Branch: `feature/desktop-mode`
(off `feature/per-window-capture`).

Status: implemented and unit/render tested on Windows. **Never run against the real VM**; the live checklist
at the end is for that.

## What it does

- Reads the same framebuffer the rootless mode already reads (QEMU's VNC server at 127.0.0.1:5915, raw
  rectangles into `fb_`; QMP screendump only as a fallback when VNC is down), and uploads only the dirty
  rectangle straight from that buffer into one GPU texture (`UpdateSubresource`, no intermediate copy).
- Draws it with a hardware-scaled textured triangle into the destination rectangle of the chosen scale mode
  (Direct3D 11 flip-model swap chain, bilinear for fit/fill, nearest for integer/native). The BGRX "X" byte is
  ignored in the shader, so the picture is never transparent.
- Renders only when something changed (an upload, a resize, an expose): a static desktop costs no GPU/CPU work.
- Input goes back through the same QEMU input path the apps use (`input-send-event` through `input_loop`:
  absolute pointer through the USB tablet, USB keyboard), so pacing, wheel merging and key-release rules are
  shared.

Files: `desktop_window.{hpp,cpp}` (window, renderer, input capture), `desktop_layout.hpp` (scale modes and
pointer mapping), `desktop_input.hpp` (modifier/button/wheel/hotkey translation), `desktop_api.hpp` (request
parser), `desktop_hotkey.hpp`, `WindowStreamer::desktop_*` (mode switching, frame feed), `wsm-desktop.sh`
(guest Dock), `wsm_winshot` `DISPLAY`/`MODES` (guest resolution).

## Entry points

| | |
|---|---|
| HTTP | `GET /api/desktop`, `POST /api/desktop` (below) on `http://127.0.0.1:17421` |
| CLI | `wsm desktop [--single] [--monitor N] [--scale fit\|fill\|integer\|native] [--windowed] [--close] [--toggle] [--modifiers windows\|mac] [--no-capture] [--guest-cursor] [--match-resolution] [--status]` |
| Hotkey | **Ctrl+Alt+M** toggles (system-wide, `RegisterHotKey`). Configure with `POST /api/settings/desktop-hotkey` (body `Ctrl+Shift+F12`; empty turns it off), the file `runtime\config\desktop-hotkey`, or the env `WSM_DESKTOP_HOTKEY`. A hotkey needs at least one modifier. Hotkey and tray open with the settings of the last explicit `open`. |
| Tray | "Mac Desktop (toggle)" in the tray menu (same behaviour as the hotkey) |

### JSON contract (for the Manager UI)

`POST /api/desktop`, body (every field optional):

```json
{ "action": "open",            // "open" | "close" | "toggle"   (default "open")
  "monitor": null,             // null = the monitor under the cursor, or 0..N-1 (EnumDisplayMonitors order)
  "scale": "fit",              // "fit" | "fill" | "integer" | "native"
  "borderless": true,          // true = fullscreen on that monitor, false = normal window
  "modifiers": "windows",      // "windows": Ctrl->Command, Win->Control   |   "mac": Ctrl->Control, Win->Command
  "capture_keys": true,        // Win key, Alt+Tab, Alt+Esc, Ctrl+Esc go to the Mac while the window has focus
  "guest_cursor": false,       // true = hide the Windows cursor over the picture
  "match_resolution": false }  // true = ask the guest to switch to the window's resolution (needs the helper)
```

Answers: `200 {"ok":true,"state":{...}}`, `400 {"ok":false,"error":"..."}` for a bad body,
`409 {"ok":false,"error":"..."}` when it cannot open (macOS not running yet, no GPU, ...).
Opening while already open applies `scale`, `borderless`, `capture_keys` and `modifiers` to the open window.

`GET /api/desktop` (also the `state` above):

```json
{ "active": true, "monitors": 2, "monitor": 0, "scale": "fit", "fullscreen": true, "keys_captured": true,
  "focused": true, "modifiers": "windows", "source": "1920x1080", "client": "2560x1440",
  "frames_rendered": 1234, "uploads": 1400, "gpu": "NVIDIA GeForce RTX 3060", "vnc": true,
  "guest_resolution_changed": false, "hotkey": "Ctrl+Alt+M", "hotkey_status": "ok" }
```
`hotkey_status` is `ok`, `off`, or why registration failed. `gpu` is `WARP` when only software rendering exists.

## Presentation

- **Scale modes**: `fit` keeps the aspect ratio and shows everything (letterbox/pillarbox bars, scaled up or
  down); `fill` keeps the aspect ratio and covers the client, cropping the overflow (centred); `integer` uses the
  largest whole-number scale that fits (pixel-exact, falls back to `fit` when the client is smaller); `native` is
  1 guest pixel = 1 Windows pixel, centred, cropped when larger. Pure functions, unit tested for 16:9, 16:10,
  21:9, 5:4 and 2x.
- **Window**: borderless `WS_POPUP` on the chosen monitor (or a normal resizable window at 3/4 of the work area
  when `borderless` is false). Per-monitor DPI aware: sizes are physical pixels. `Ctrl+Alt+Enter` switches
  fullscreen <-> window; `Alt+F4` / the close button leaves the mode.
- **Cursor**: the Windows cursor (arrow) is shown over the picture. QEMU's VNC server only sends the guest
  cursor as a separate pseudo-encoding which WSM does not request, so the framebuffer has no cursor in it and
  there is no double cursor. If the reims vGPU turns out to draw the cursor into the scanout, use
  `guest_cursor:true` (hides the Windows cursor). **Not verified.**
- Idle: no uploads -> no renders. Measured numbers below.

## Input

- **Mouse**: Windows client pixel -> picture (through the letterbox / crop of the scale mode) -> QEMU absolute
  axes 0..32767 across the whole guest screen, so it is independent of the guest resolution. A click on a
  letterbox bar is ignored; a drag that leaves the window keeps working (mouse capture). Buttons: left, right,
  middle, back (X1 = QEMU `side`), forward (X2 = `extra`). Wheel: vertical notches are merged by the existing
  input thread; **horizontal wheel** is sent as QEMU `wheel-left`/`wheel-right` (untested: depends on the
  guest's USB tablet descriptor).
- **Keyboard**: physical keys as QEMU qcodes (the streamer's `vk_to_qcode`). Modifier modes:
  `windows` (default) Ctrl->Command, Win->Control, Alt->Option, so Ctrl+C/V/S/Z/T/W do what a Windows user
  expects; `mac` is the physical layout of a Mac keyboard (Ctrl->Control, Win->Command, Alt->Option).
  AltGr is forwarded as Option (right Alt), the fake Left Ctrl Windows adds is dropped (as in rootless mode).
  Auto-repeat is left to macOS. Focus loss releases every key and button held.
- **System keys**: while the window has focus and the keyboard is *captured*, a low-level keyboard hook
  sends the Windows key, Alt+Tab, Alt+Esc and Ctrl+Esc to the Mac instead of Windows. **Ctrl+Alt+Win**
  releases/recaptures the keyboard (a small notice shows for ~3 s whenever the state changes or the window
  gets focus). Not capturable by any app: Ctrl+Alt+Del, Win+L, Secure Attention Sequence. Alt+Tab on the Mac
  side: use Ctrl+Tab (= Command+Tab with the default mapping). `Alt+F4` closes the window (leaves the mode).
- **Caps Lock**: on focus the guest's idea of Caps Lock is brought in line with Windows' (a 150 ms tap);
  tracked from then on. Num Lock has no macOS equivalent and is not forwarded.
- **Text / IME / Unicode**: input methods are macOS's own, as in the app windows; `VK_PACKET` text and emoji use the same path as the app windows (US-typeable
  characters as key events, everything else through the helper's `TYPE`, which needs the Accessibility grant,
  see `per-window-capture.md`). Known gap: letters on a non-US layout still map as US keys.

## Switching modes

Entering (`desktop_open`): the window is created first; then `desktop_active_` is set, the per-app Windows
windows are **hidden** (not closed, compositor "parked": new and updated windows stay hidden), winshot gets
`UNSUB` and the guest-side Dock script runs; `WindowStreamer` stops cropping/masking and presents the
framebuffer instead. The Mac apps keep running. The window reporter (JXA) keeps running because it carries the
clipboard sync and the screen size.
Mode-specific rootless behaviour is switched off while the mode is on: window fitting by dragging, "leave macOS
full screen again" (macOS full screen is yours in this mode), quitting an app when its last window closes is
only ever triggered by Windows-side close actions, which do not exist here.
Leaving (`desktop_close`, from the hotkey, the API, the tray, closing the window or daemon shutdown): the window is
destroyed, held input is released, the app windows are shown again exactly where they were (nothing was moved),
winshot resubscribes on the next window list, the Dock script restores the rootless settings, and a changed
guest resolution is restored (`DISPLAY RESTORE`).
**No VM restart is needed** for any of this. `REIMS_VGPU_WINDOW` stays `0`: the frames come from VNC, never from
QEMU's own window.

### Dock and menu bar

`wsm-trim.sh` hides the Dock for good (autohide with an 86400 s delay) so it never appears inside a cropped app
window. `wsm-desktop.sh on` shows it again (autohide off, the two timing keys deleted, `killall Dock`, only when
something actually changes) and writes a marker file (`~/Library/Application Support/WSM/desktop-mode`).
`wsm-trim.sh` was changed to **skip** its Dock rules while the marker exists, so a reconnect during the mode does
not hide the Dock again. `wsm-desktop.sh off` removes the marker and restores the rootless values. The menu bar
is not hidden by `wsm-trim.sh`. Other `wsm-trim.sh` choices that stay in force in Desktop mode: hot corners off,
Stage Manager off, desktop widgets hidden, **no desktop icons** (`CreateDesktop false`, changing it needs a
Finder restart that would close Finder windows), no Spotlight indexing helpers.
Crash safety: on every (re)connect the streamer runs `wsm-desktop.sh sync on|off` according to its own state
**before** `wsm-trim.sh`, so a daemon that died in Desktop mode comes back in rootless mode with the Dock hidden
again (Desktop mode is deliberately not persisted across daemon restarts; only the last options are).

## Resolution

Findings from the source:
- The guest display size is a **device property fixed at VM start**: `-device reims-graphics-pci,...,resolution=WxH`
  (`vm_manager.cpp`, `VmConfig::display_width/height`, default 1920x1080). The runtime VM itself is configured
  through the external `reims-ctl` (`reims set wsm-default --env ...`); nothing in this repository changes the
  resolution while the VM runs.
- The VNC reader already handles `DesktopSize` (the framebuffer is reallocated and a full dirty rectangle is
  signalled), and the renderer recreates its texture on a new size. So *if* the guest changes mode, the picture
  follows.
Implemented: letterbox/fill/integer/native for any monitor size (always works), and **optionally**
(`match_resolution:true`) a guest-side attempt through `wsm_winshot`: `DISPLAY <w> <h>` picks the mode of that
size (else the largest of the same aspect ratio that is not bigger) with `CGConfigureDisplayWithDisplayMode`
for the session only; `DISPLAY RESTORE` goes back; `MODES` lists what the guest offers. **Untested; whether the
reims vGPU exposes any other mode is unknown.** If `MODES` shows a single mode, the next step is to make the
resolution a persisted setting that is applied through the VM's device property at the next start (a VM
restart), which needs a decision (see the end).

## Quality, full-screen toolbar, multiple screens (branch `feature/desktop-quality`)

Owner feedback: full screen looked soft, no toolbar, no obvious way out, one screen only.

### What the guest can really offer (measured on the live VM, macOS 26)

- `CGDisplayCopyAllDisplayModes` (with duplicate/low-res modes) returns **one** mode: 1920x1080, 1x, no HiDPI. So
  `DISPLAY`/`match_resolution` cannot work; there is nothing to switch to.
- QEMU's VNC server does answer ExtendedDesktopSize, but a client `SetDesktopSize` (2560x1440) is answered
  "invalid layout" and the guest stays 1920x1080: the vGPU only follows its own window, which WSM runs with
  `REIMS_VGPU_WINDOW=0`.
- The size is the device property `reims-graphics-pci.resolution` (empty = 1920x1080) and `displays` (1..4, default 1);
  both are read **only at VM start**. `-global reims-graphics-pci.resolution=2560x1440 -global reims-graphics-pci.displays=2`
  was verified on a scratch QEMU (properties read back, two VNC heads via `-vnc ...,display=gfx,head=1`), **but
  not with a booted macOS** (no second VM; the live one was not restarted). What macOS then picks (and whether it
  offers a "looks like 1920x1080" HiDPI mode) is unverified.

So: sharp *without* a restart = better resampling; native 1:1 = a restart with
`scripts\set-guest-display.ps1 -Resolution 2560x1440` (writes the QEMU args via `reims-ctl set`, keeps WSM's own args;
`-Reset` undoes it; it restarts nothing).

### Resampling (works now, no restart)

DPI awareness (per-monitor v2), a flip-model swap chain at the exact physical client size (`DXGI_SCALING_NONE`), the
destination rectangle in whole pixels, no DWM scaling: a real screen capture of the 2560x1440 monitor equals the swap-chain
read-back bit for bit. What was soft was only the GPU's bilinear filter at 1.333x. `filter` (API, CLI `--filter`, Manager
"Picture sharpness"): `auto` (default) = nearest at whole-number ratios (1x, 2x: lossless), Catmull-Rom bicubic for
upscales, Lanczos-3 for downscales; or force `nearest|bilinear|bicubic|lanczos`. `sharpen` 0..1 is an optional unsharp
mask (0.35 already shows halos; off by default). Resampling is done in the framebuffer's own sRGB-encoded space (no
conversion; 1:1 stays exact). Shader model 5 GPUs only; older ones stay bilinear (`hq_filters:false` in the state).
Measured on a real macOS frame, 1920x1080 -> 2560x1440 (mean horizontal edge gradient of a text crop): bilinear 10.0,
bicubic 12.0 (+20 %), Lanczos 13.2 (+32 %), Lanczos+sharpen 0.35 16.5 (+65 %). Still not native: only a guest at
2560x1440 is pixel-perfect.

### Full-screen toolbar and exits

- Pointer resting on the top edge row for 350 ms (menu bar clicks never trigger it) or **Ctrl+Alt+F10** shows a floating
  bar (separate layered window: it takes its own clicks, never forwarded to the Mac, never steals focus; hidden = gone,
  so nothing blocks the Mac). It hides 2 s after the pointer leaves; keyboard-opened it stays until Esc/F10.
- Buttons: Exit full screen (-> window), Scale (cycle fit/fill/integer/1:1), Display (cycle monitors, then "Span all"),
  Keys (Mac/Windows capture), Screenshot (the Mac frame at guest resolution -> PNG in `Pictures\WSM` and the
  clipboard), Settings (opens the Manager), Close (leave Desktop mode). Keyboard: Ctrl+Alt+F10, then Left/Right/Tab,
  Enter/Space, Esc.
- Always available: **Ctrl+Alt+Enter** (full screen <-> window), **hold Esc 1.5 s** (leave full screen), the global
  desktop hotkey (e.g. Ctrl+Alt+F12), **Ctrl+Alt+Win** (release the keyboard). On entering full screen a hint is
  shown for 7 s naming these, so the captured Win key can never trap the user.

### Multiple screens: what really works

- **Pick the monitor**: `monitor` (API/CLI/Manager) and the toolbar's Display button move the window.
- **Span** (`span: "all"` or `"0,2"`, CLI `--span [all|0,2]`, toolbar "Span all"): one borderless window over the
  bounding box of the chosen monitors (the owner's three: 6400x1613; gaps in the arrangement stay black). With a 1920x1080
  guest it is stretched, i.e. only useful once the guest size matches (`set-guest-display.ps1 -Resolution 4480x1440` for the
  1440p + right 1080p pair), which needs a restart.
- **True extra Mac displays** (one real Mac display per Windows monitor): wired on heads 2 and 3 of the vGPU, off by default, restart-bound:
  see [multi-display.md](multi-display.md) (`wsm display on`, `[vm.display.extra]`, Manager > Devices & Notifications > Devices). With it on and a Desktop open
  without `--span`, each monitor gets its own borderless window (monitor 0..2 -> head 0, 2, 3 by index order, head 0 on the primary
  monitor by default) and its own pointer routing. **Span all keeps working exactly as before** and wins when a span is requested;
  `wsm desktop --single` opens one display although the feature is on.
- `match_resolution` stays a no-op on this vGPU (one mode).

New state fields: `filter`, `filter_used`, `sharpen`, `hq_filters`, `dest`, `span`, `toolbar_visible`.
Evidence of this work (real macOS frame on the 2560x1440 monitor) is described in the commit/report, not committed (it shows private content).

## Robustness

| situation | behaviour |
|---|---|
| VM paused / resuming | frames stop, the last picture stays; input is queued by the existing input thread; the capture loop resumes by itself (VNC reconnects, `fb_` keeps its content) |
| VNC down | the capture loop falls back to QMP screendumps (RGB converted to BGRX, whole frame) |
| guest resolution change | `DesktopSize` -> new texture, whole-frame upload, layout recomputed |
| window loses focus | all keys and buttons released, keyboard hook removed |
| monitor hotplug / DPI change | `WM_DISPLAYCHANGE` refits the fullscreen window to its monitor; `WM_DPICHANGED` resizes a windowed one |
| daemon restart in Desktop mode | comes back in rootless mode; guest Dock restored by `sync off` (above) |
| second open / close | idempotent; concurrent close from hotkey and window close is safe |
| winshot helper down | irrelevant to the picture; only `TYPE` text and `DISPLAY` are unavailable |

Audio (QEMU `dsound`), clipboard sync (the JXA reporter keeps running), the WebDAV drive share and the SSH
services do not depend on which window shows the screen and are unchanged.

## Performance

Measured on this PC (RTX 3060, Windows 11), **renderer only**, with a synthetic 1920x1080 screen
(`wsm_desktop_bench`, windowed; process CPU time over 5 s; no guest involved):

| scenario | uploads/s | renders/s | wsmd-side CPU for the window |
|---|---|---|---|
| static desktop | 0 | 0 | 0.0 % of one core |
| clock / cursor-sized updates (200x100, 10/s) | 8 | 8 | 0.9 % |
| window drag (800x600, ~60/s requested) | 44 | 44 | 2.8 % |
| full-screen video (1080p, ~60/s requested) | 51 | 51 | 10.6 % |
| uploads as fast as possible | 234 | 171 | 56.7 % (memory-copy bound, coalesced) |

Not measurable without the guest, so **unknown**: QEMU's CPU with a static desktop and with video; the cost of
the VNC reader (raw 32-bit rectangles: a full-screen video is ~8 MB per frame over loopback, read and copied
under `fb_mu_` by `vnc_loop`, a likely cost at 60 fps); and the input-to-pixel latency (the existing rootless
measurement was 54-106 ms key-to-pixel in Safari, dominated by QEMU's VNC refresh interval, which WSM's QEMU
already lowers to 16 ms; the renderer adds at most one frame). The idle wake-up of the capture loop in Desktop
mode is a 250 ms timeout (VNC) or 100 ms (screendump), not a busy loop.

## Limitations / known gaps

- One Desktop session at a time: one monitor, a span across several (see above), or one window per monitor with the extra Mac displays on ([multi-display.md](multi-display.md)).
- No desktop icons (see above). No clipboard images/files (text only, as in rootless mode).
- The Windows cursor, not the guest's, is shown (see above).
- Num Lock is not synced; Caps Lock sync assumes macOS honours a 150 ms tap.
- Physical-key layout of non-US keyboards is US-based.
- The Mac's own full-screen apps work, but the Dock/menu bar slide in over them as on a real Mac.
- `match_resolution` is a best-effort experiment.

## Decisions needed from you

1. **Default scale mode**: `fit` (always correct, bilinear blur when the monitor is not an integer multiple
   of 1080p) versus `integer` (sharp on 2160p, but small on 1440p). Currently `fit`.
2. **Resolution**: is a VM restart acceptable for a persisted "guest resolution" setting (the only way the
   source shows to get a native-resolution Mac screen if the vGPU has a single mode)?
3. **Default modifier mapping**: Windows-style (current) or Mac-style?
4. Is **Ctrl+Alt+M** a good default hotkey (Ctrl+Alt combinations are used for AltGr on some layouts; AltGr+M
   would trigger it on e.g. a Polish layout)?
5. Should Desktop mode remember being on across a daemon restart (currently it does not)?

## Live test checklist (needs the real VM)

Prepare: build from `feature/desktop-mode`, swap `wsmd.exe`/`wsm.exe`, start WSM and wait until a Mac app can
open. Keep `logs\window-stream.log` open (`desktop mode: ...` lines).

1. `wsm desktop --windowed` -> a window titled "macOS" shows the Mac desktop with the menu bar and the Dock
   within ~2 s. `GET /api/desktop` shows `active:true`, `vnc:true`, `source` 1920x1080.
2. The Dock is visible and not hidden after a minute (reconnect/trim must not hide it).
3. Mouse: hover/click in the Dock and the menu bar (menus open), drag a Finder window, right-click, middle
   click, scroll vertically (also fast), scroll horizontally in a wide view. Clicks on the letterbox bars do nothing.
4. Resize the window and switch scale modes with `wsm desktop --scale fill|integer|native|fit` (reopen applies
   them): picture stays correct, the pointer lands where the cursor is drawn at every mode.
5. Keyboard: type text in TextEdit; Ctrl+C / Ctrl+V / Ctrl+Z / Ctrl+S act as Command; Shift/AltGr characters;
   hold a key (no stuck repeat); switch focus away and back (no stuck modifiers); Caps Lock on Windows then
   click the window (guest Caps Lock follows).
6. `wsm desktop --close` / Ctrl+Alt+M: the window closes; the Mac app windows reappear **at their old
   positions** and are live again (open Safari first, move it, re-check). Per-window frames resume (log
   `winshot: ...`). The Dock disappears again after a few seconds; open an app and confirm no Dock pixels in its
   window.
7. Fullscreen: `wsm desktop` (borderless, monitor under the cursor). The Windows key does not open Start (with the
   default mapping it is Control on the Mac); Alt+Tab does not switch Windows apps; Ctrl+Alt+Win releases the
   keyboard (a notice appears) and the Win key then opens Start; press the combination again to recapture.
   Ctrl+Alt+Enter toggles windowed.
8. Two monitors: `--monitor 1`; drag the mouse between monitors; unplug/replug the second monitor while it is
   open (window refits, no crash).
9. Hotkey: Ctrl+Alt+M toggles from any app; change it with `POST /api/settings/desktop-hotkey`.
10. Tray: "Mac Desktop (toggle)".
11. Video: play a video full screen in the Mac; watch the CPU of `wsmd.exe` and `qemu-system-x86_64.exe` in Task
    Manager (note: static desktop vs. video), and whether motion is smooth. Report the numbers.
12. Pause/resume: stop activity for the idle timeout so the VM pauses while the desktop window is open (or
    pause it by hand); open an app or press a key; the picture resumes.
13. Kill `wsmd.exe` while the mode is on, start WSM again: it must be in rootless mode, Dock hidden after the
    first connection.
14. Text: with the winshot helper running, paste/type non-ASCII text (SendInput Unicode, an emoji): it appears
    (needs the Accessibility grant); without the grant only ASCII is typed.
15. `wsm desktop --match-resolution --windowed`: look at `logs\window-stream.log` for `winshot: helper says:
    DISPLAY ...`/`ERR display ...` and at `MODES` via the helper; report what modes the guest offers.
16. Resolution/cursor: check there is only one cursor; if two, retry with `--guest-cursor`.
