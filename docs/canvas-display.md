# Canvas display (window mode, Step B)

Status: **code only, off by default, nothing verified live.** The pure logic is unit tested on Linux; the Windows files pass a MinGW
syntax check; the guest's Objective-C (`wsm_winshot.m`) was **not compiled** (no macOS SDK where it was written); the Manager page (C#/XAML)
was not built. The design and the measurements it rests on are in [step-b-canvas-display.md](step-b-canvas-display.md). The checks
the PC-side tester must run are at the end of this page.

## What it does

With the setting on, window mode plugs in a second Mac display (head 1, 2560x1440 at 1x, at `(2560,0)` right of display 0) and moves
every ordinary app window it streams onto that display, side by side and never overlapping. The host reads head 1's framebuffer and
crops each window from it by its geometry. Because no window covers another there, no masking is needed and no per-window capture
(ScreenCaptureKit, `wsm_winshot` frames) runs for those windows. Everything that does not qualify stays where it is and uses the
existing path (crop of display 0 and/or `wsm_winshot` frames).

With the setting **off** (the default) the controller thread wakes every 250 ms, reads the settings file every 2 s and does nothing
else: no plug, no `PLACE`, no `WARP`, no frame source. The pointer mapping, crops, window subscription and QEMU arguments are then exactly
as before (every new branch is behind `canvas_->routed()`, `pointer().use`, `moving()` or `resize_target()`, which are false/empty
while nothing is plugged).

## Settings

| Where | What |
|---|---|
| `runtime\config\canvas-display.json` | `{"mode":"off|auto|on","source":"auto|vnc|screendump","gap":48}`; read by the streamer every 2 s (no restart) |
| `GET|POST /api/settings/canvas-display` | wsmd (bearer token as every endpoint). Answers `{ok, settings, restart_needed, vnc_head1, state}`; `state` is the controller's live state (below) |
| `wsm.toml` | `[windows] canvas = "off|auto|on"`, `canvas_source = "auto|vnc|screendump"` (`wsm config apply`; see [wsmfile.md](wsmfile.md)) |
| Manager | Devices > Displays > "Canvas display for window mode" (Off / Auto / On, Experimental) |
| `WSM_CANVAS=off|auto|on` | environment of wsmd: overrides the file's mode (for tests on the PC) |

* **off**: as before.
* **auto**: use the canvas when everything it needs is there (helper with `canvas=1` and `ax=granted`, `display-changes` true, display 1 in
  `DISPLAYS`, a frame of the right size); otherwise the existing path, silently. A failure keeps it off until window mode starts again or the
  setting changes. A lost helper (guest restart) is not a failure: it plugs again 10 s after the helper is back.
* **on**: the same, but a failure is retried every 30 s.
* **source**: `auto` uses VNC head 1 (`127.0.0.1:5916`) when it listens, else QMP `screendump` of head 1 (about 10 fps); a VNC source that fails 3
  times in a row is replaced by screendumps at once. `vnc` / `screendump` force one.

The VNC server for head 1 (`-vnc 127.0.0.1:16,display=gfx,head=1`) can only be added at VM start. `RuntimeHost::apply_profile` adds it to
vm.toml's extra args when the canvas mode is not `off` and the source is not `screendump`. With the canvas off the condition and the arguments are exactly as before.
`restart_needed` in the API answer says that the running VM does not have that server yet (auto uses screendumps meanwhile).

## How it runs (files)

| Piece | File |
|---|---|
| Geometry, crop maths, per-display pointer values, window classification, non-overlapping layout | `src/wsm-runtime/include/wsm/canvas_layout.hpp` (pure) |
| Settings, QMP texts and masks, state machine, placement planner, pointer display tracker | `src/wsm-runtime/include/wsm/canvas_state.hpp` (pure) |
| `GET/POST /api/settings/canvas-display` | `src/wsm-runtime/include/wsm/canvas_api.hpp` (portable), wired in `wsmd.cpp` |
| Frame sources (VNC head N, screendump head N) behind `CanvasFrameSource`; `CanvasController` thread | `canvas_display.hpp`, `src/wsm-runtime/src/canvas_display.cpp` |
| Window streamer integration | `window_streamer.cpp` (see below) |
| Host side of the helper protocol | `winshot_protocol.hpp` (parsers), `winshot_client.cpp` (`warp`, `displays`, `winstate`, `set_fullscreen`) |
| Guest side | `src/wsm-guest-agent/wsm_winshot.m` (`WARP`, `DISPLAYS`, `WINSTATE`, `FULLSCREEN`), `common/wsm_canvas.h` (parsers/formatters, C, tested) |
| QMP screendump of a head | `QmpUnixClient/QmpSession::capture_screendump_ppm(path, err, head)` |
| QEMU argument | `runtime_host.cpp`, `canvas::extra_args` |
| wsm.toml | `wsmfile/model.hpp` (`[windows]`), `wsmfile/plan.hpp`, `docs/wsmfile.schema.json`, `docs/wsmfile.md` |
| Tests | `tests/wsm_canvas_tests.cpp`, `tests/guest/test_canvas.c`, additions in `wsm_window_offsets_tests`, `wsm_wsmfile_tests` |

### Helper protocol additions (`wsm_winshot`, its HELLO says ` canvas=1`)

```
WARP <x> <y>            -> WARPED <x> <y>               CGWarpMouseCursorPosition (global CG points), then re-associate the mouse
DISPLAYS                -> DISPLAYS <n> <id>,<x>,<y>,<w>,<h>,<scale>,<main>;...   also sent unasked when it changes (checked every second)
WINSTATE <wid>          -> WINSTATE <wid> fullscreen=0|1 minimized=0|1 role=<AXSubrole> modal=0|1
FULLSCREEN <wid> <0|1>  -> FULLSCREEN <wid> <0|1>       sets AXFullScreen and waits for it (up to 2 s)
```

Errors are `ERR <command> ...`; an older helper answers `ERR unknown command: <CMD>` and has no `canvas=1`, so the canvas never starts with it.
`PLACE`, `WINSTATE` and `FULLSCREEN` run on one serial queue in the helper; `WARP` and `DISPLAYS` answer at once. On the host, `WARP` has its own
request slot so a pointer warp never waits behind a slow `WINSTATE`.

### State machine (`canvas::Machine`)

`off -> plugging -> wait-displays -> ready`, `degraded` on a failure.

* **plugging**: `qom-get display-changes` must be true, `qom-get connected`, `qom-set connected <mask | 2>` (other bits kept).
* **wait-displays**: `DISPLAYS` every 500 ms; up to 6 s for display 1 to appear (same scale as display 0) and 8 s for a frame of its size from the
  frame source.
* **ready**: every window list (about 10 a second) the planner decides moves; failures: helper gone (back to off, re-plug 10 s after it returns),
  display 1 gone or changed, frame source failed 3 times.
* **teardown** (setting off, window mode off or in Mac Desktop mode, a failure, WSM stopping): windows WSM placed go back to their first frame on
  display 0 (bounded to 4 s), the frame source stops, `qom-set connected <mask & ~2>` (macOS moves anything left back by itself).
  Display 0 freezes for 1-2 s at each plug and unplug (measured); `freeze_until()` exposes that window.

### Which windows go to the canvas (`canvas::classify`)

Only: layer 0, not a menu/popover/toolbar popup, not owned (sheets, dialogs and panels have an owner), not in WSM's fullscreen, not system UI
(Dock, Window Server, notification centre, ...), at least 40x40 and fitting the canvas's visible area (2560x1409 below its menu bar),
`WINSTATE` known and not fullscreen, minimized or modal, and `AXSubrole == AXStandardWindow`. Everything else stays on the existing path. A
window whose placement macOS refuses 3 times stays where it is. Windows that no longer qualify and that WSM placed (grew larger than the canvas,
turned into something else) go back to display 0. A canvas window that enters macOS fullscreen gets `FULLSCREEN <wid> 0` first (fullscreen takes
over display 1's whole Space).

Windows that lie wholly on display 1 but were not placed by WSM (its menus, sheets, popovers, a window macOS opened there) are cropped from the
canvas as well: their pixels exist only there.

### Layout (`canvas::layout`)

Stable first-fit: a window keeps its slot while it fits; a window that grew keeps its place only if it still fits after the others, otherwise it
moves; new windows take the top-most, then left-most free spot (candidate corners), with a 48 pt gap (shadows). Windows that do not fit are
listed as unplaced and stay on the existing path. Moves are rate-limited (one per window per 250 ms, none while a mouse button is held or the
user drags that window's edge).

### Pixels (window streamer, `capture_loop`)

Before head 0's frame is locked, all canvas windows of the round are cropped from head 1 in one lock of the frame source: only windows whose
area changed (VNC dirty rectangle), all of them every 2 s, alpha set to 255, corners rounded as before. A window WSM placed is cropped only
once it has sat in its slot for 2 lists in a row and no other app's window overlaps it; until then its Windows window keeps its last frame.
Canvas windows are left out of `wsm_winshot`'s subscription.

### Pointer (`queue_abs`, `input_loop`)

The tablet maps 0..32767 over the display the guest cursor is on and cannot cross displays. While display 1 is plugged, each absolute point
is mapped over its own display (`floor((px+0.5)*32768/W)`), and when the target display changes the input queue carries a `P` item before the
movement: the input thread sends `WARP` (waits up to 250 ms), then one absolute value 64 units off (QEMU drops a repeated value), then the
movement. A failed warp makes the next event try again. Keyboard input is unchanged.

### Windows windows stay put (`window_offsets.hpp`)

Host position = Mac position + offset. When WSM moves a Mac window itself (onto the canvas, within it, back home, or macOS moving it at the
unplug), `Book::shift` changes that window's offset by the opposite amount, so its Windows window does not move (windows owned by it are
compensated by their own observed movement). A resize from Windows (Snap, maximize) of a canvas window is clamped to the canvas area instead of
display 0.

## Diagnostics

* `GET /api/settings/canvas-display` -> `state`: `{state, why, plugged, active, frame_ok, displays[], windows[{wid, owner, assigned, clean, why}],
  unplaced, placed, warps, warp_failures, source{kind, frames, failures}}`.
* `logs\window-stream.log`: lines starting with `canvas:` (state changes, plug/unplug, every placement with the frame macOS gave, displays,
  frame source choice) and `winshot: ... canvas display` notes for cropped windows.

## Known limits

* The canvas is 2560x1409 usable; larger windows stay on display 0 (existing path). A per-display resolution list is not set (L1 in the design doc).
* `screendump` of head 1 is ~10 fps: slower than Step A's crops. The canvas pays off only with VNC head 1 (L1).
* A window with no slot because the canvas is full, that macOS opened on the canvas display anyway, is moved to display 0 (it would cover
  the placed windows and make them all fall back to ScreenCaptureKit); it returns to the canvas when a slot frees up.
* Not handled yet (B10): Mission Control / Dock on display 1, document sheets' geometry, apps that keep reopening on display 0, the mode of
  display 1 changing at run time (the frame then does not match `DISPLAYS` and the canvas degrades).
* Head plan: head 0 main, **head 1 the canvas**, heads 2 and 3 the extra Mac displays of Desktop mode ([multi-display.md](multi-display.md); `second_display.hpp`,
  `/api/settings/second-display`, `[vm.display.extra]`). Desktop mode tears the canvas down, the extra displays wait for head 1 to be unplugged and unplug their
  own heads before the canvas may plug again; both write the device's `connected` mask and are never active together. macOS reorders displays when a head is
  plugged (measured: a plugged head 2 landed at x=5120 and head 1 moved), which is why `canvas_index` looks for the display with id main + 1 first (the position rule is the fallback).

## Checks for the PC-side tester

Nothing here has run. In order:

1. **Baseline, setting off.** Window mode with a few apps: behaviour, `wsm window-stats` and `window-stream.log` as on `feature/all` (no `canvas:`
   lines at all; no `head=1` added to vm.toml). Pointer clicks/drags/scroll, resize from Windows, Snap, WSM fullscreen, Desktop mode.
2. **Guest build.** Build and deploy `wsm_winshot` (the Objective-C was not compiled): HELLO must contain ` canvas=1`; by hand over the tunnel:
   `DISPLAYS`, `WARP 2600 200` (cursor moves to display 1 when plugged), `WINSTATE <wid>` for a Safari window (`role=AXStandardWindow`),
   `FULLSCREEN <wid> 1` then `0`.
3. **L1 (VNC head 1 frame rate, needs one VM restart).** Set `[windows] canvas = "auto"` (or the Manager switch), restart the Mac, check vm.toml
   has `-vnc 127.0.0.1:16,display=gfx,head=1` once, and that `GET /api/settings/canvas-display` shows
   `vnc_head1: true` and `source.kind = "vnc"`. Measure fps of an animated canvas window (`wsm window-stats`) against display 0's VNC and against
   `source = "screendump"`. Go/no-go for the canvas rests on this number.
4. **L2 (placement and crops).** Five apps: windows move to display 1 without overlap and their Windows windows do not jump (offset
   compensation); crops are exact (no 1 px shift, no neighbour or desktop pixels, corners); new windows, closing, an app growing a window
   (the layout moves it), resize and Snap from Windows (clamped to 2560x1409), a window larger than the canvas (goes back to display 0, shown
   by the old path), macOS fullscreen on a canvas window (exits it), WSM fullscreen (window to display 0 and back to its slot), minimize.
   Menus, popovers, sheets and dialogs of canvas windows: where they open (display 1 expected) and whether they show on Windows.
5. **L3 (input).** Clicks, double clicks, drags (including dragging between a canvas window and a display-0 prompt), right clicks, scroll,
   keys into canvas windows; a permission prompt on display 0 right after; `warps` vs `warp_failures` in the state; whether events right after a
   `WARP` are dropped (CGWarpMouseCursorPosition suppresses local events for a moment; the helper re-associates the mouse, which should end it:
   verify that a click right after a display change lands).
6. **Plug/unplug.** Turning the setting off/on while window mode runs, entering/leaving Desktop mode, quitting WSM, restarting `wsm_winshot` and
   restarting the Mac while plugged: windows come back to display 0 where they were, Windows windows stay, display 1 is unplugged
   (`qom-get connected` = 1), display 0's 1-2 s freeze does not trigger anything else.
7. **Fallbacks.** Without Accessibility for `wsm_winshot`, with an older helper, with `display-changes` false (before the driver is up), with
   `source = "vnc"` and no VNC server: the state says why and window mode behaves as with the setting off.
8. **Load.** Guest WindowServer CPU and host CPU with the canvas (VNC) vs per-window capture, with 5 animated windows.
