# Window resize: Mac <-> Windows (rootless mode)

Resize grips, resize speed, the Mac display resolution and the size feedback loop of window mode: see
[window-mode-resize.md](window-mode-resize.md).

## Symptom
Green traffic light (WSM fullscreen) or Windows Snap/Maximize left the Mac window at another size than the
Windows window: black bars around the picture, or a Mac window shrunk to 220 pt after leaving fullscreen.
Evidence (live guest, installed build): `media/window-resize/before-green-fullscreen*.png`,
`before-normal.png`, `before-maximize.png`.

## Root causes (measured with `GET http://127.0.0.1:17421/api/stream/windows` + window rects)
1. **Open-loop Mac resize.** `WindowStreamer::drag_place` (the Mac window is sized with pointer edge drags, no
   Accessibility needed) planned all four edge drags from one early reading. One stolen/partial drag left the window
   at a size nobody asked for: after the green button Safari ended 1920x1006 at y=74 instead of 1920x1049 at y=31
   (Windows window 1920x1080 -> 74 pt black band), and restoring left it 1235x220.
2. **Snap by dragging the title bar was never sent to the Mac**: `WM_SIZE` arrives while the modal move loop runs
   (`in_move`) and was suppressed; `WM_EXITSIZEMOVE` only handled edge drags.
3. **Mac -> Windows fought Windows -> Mac**: every geometry update from the Mac `SetWindowPos`-ed the Windows window
   back to the Mac size, undoing a Snap/Maximize the Mac had not caught up with (or could not follow: min/max size).

## How the Mac window is resized
**With Accessibility (preferred).** `wsm_winshot` gets Accessibility from the unattended grants
([unattended-grants.md](unattended-grants.md)) and says so in its `HELLO` (`ax=granted`). `drag_place` then sends
`PLACE <wid> <x> <y> <w> <h>` and the helper sets the window's `AXSize`, `AXPosition` (and the size again, in case the
screen's edge held it back) in one step. It answers with the frame the window really has (`PLACED ...`; an app may
refuse a size) or `ERR place <wid> <reason>`. The AX window of a `CGWindowID` is found with the private
`_AXUIElementGetWindow` when it exists, else by matching its frame against the window server's bounds (an ambiguous
match moves nothing). The host waits at most 2 s. `logs\window-stream.log` shows
`place <wid>: want ... got ... via accessibility in N ms`, or `accessibility failed (<why>), dragging the edges`.
Parsing and matching: `src/wsm-guest-agent/common/wsm_place.h` (`tests/guest/test_place.c`); host side
`winshot_protocol.hpp` (`place_command`, `parse_place_reply`, `hello_ax`) and `WinshotClient::place`.

**Without it (fallback).** QMP pointer events press the window's edge (1 pt inside) and drag it (`edge_drag`), one
edge at a time, about half a second each, in the closed loop below. That was the only path before and the reason
Snap and Maximize "readjusted slowly" and sometimes stopped short.

Live edge drags on Windows keep using the pointer (`on_resize_drag`): macOS resizes its own window as the edge moves.
Every edge works, the top one included: a 3 pt band along the top (and the top corners) starts Windows' size loop,
the drag is mirrored on macOS's top resize band, and the picture stays anchored to the bottom while the top moves.
When the drag ends and Accessibility is there, the final frame is set exactly with `PLACE` (a pointer drag could end
a few points short).

## Fix
`src/wsm-compositor/include/wsm/window_sync.hpp` (pure, unit tested: `tests/wsm_window_sync_tests.cpp`):
- `EdgePlanner`: closed loop. Drag **one** edge, wait until the window stops moving, re-measure, plan again. Edges
  that grow first, then shrinking ones. An edge that did not move after two drags is at the app's min/max (or the
  screen edge): blocked, limit learned (`learn_limits`), bounded to 12 drags. `drag_place` logs
  `place <wid>: want ... got ... after N drags` to `logs\window-stream.log`.
- `SizeSync`: loop guard. A size we asked for / applied is an echo and is ignored for 1.2 s; a size the Mac refused
  is not asked again for 5 s; four direction flips in 2.5 s make Windows (the side the user operates) win for 3 s.
- `centered_placement`, `track_limits`: letterbox and Windows min/max track size.

`compositor.cpp`:
- **Windows -> Mac**: `WM_SIZE` (Snap, Maximize, Win+arrows, FancyZones), `WM_EXITSIZEMOVE` (snap by dragging the
  title bar), edge drags (existing live path) -> `WindowActionKind::Resize` -> runtime `request_place` (debounced
  60 ms with Accessibility, 150 ms for the pointer fallback; final size wins). Sizes are `client px / ui_scale` = runtime points, so monitor DPI does not matter;
  `WM_DPICHANGED` ignores Windows' suggested rectangle (it would be read as a user resize).
- **Mac -> Windows**: the Windows window follows the Mac window (zoom, app resize, Stage Manager) **unless** it is
  maximized, snapped/tiled (`IsWindowArranged`, looked up at run time; older Windows builds only have the maximized
  test) or was sized by Windows in the last 2.5 s; then the Mac is asked to fit it instead (no `SetWindowPos`,
  so Snap is not undone). If the Mac still differs after 2.5 s it is at its min/max: the limits are remembered and
  exposed via `WM_GETMINMAXINFO` (Windows min/max track size); a maximized or snapped window shows the Mac window 1:1
  centered on black (`letterbox`), a normal one shrinks to the Mac size. Before, a snapped tile the edge drags had not
  reached within 2.5 s was shrunk back to the Mac size: the tile was "not respected".
- **Maximize** (Win+Up, a drag to the top of the screen, a double-click on the title bar) fills the monitor's
  **work area**. These windows have no Windows caption, and for such windows Windows' default maximized size is the
  whole monitor, taskbar included: maximizing looked like fullscreen ("it full screens the whole thing").
  `WM_GETMINMAXINFO` now always gives the work area (and the learned app limits on top). No resize band while
  maximized.
- **Title-bar double-click** maximizes or restores, as in any Windows app. The Mac gets only the first click, so its
  own double-click action (zoom or minimize, per System Settings) does not run as well.
- The Mac window cannot be bigger than the Mac's screen. In window mode the streamer therefore grows the Mac screen
  to the largest monitor (in Mac points: pixels / UI scale) when that monitor is bigger, through `wsm_winshot`
  `DISPLAY <w> <h>` (the closest display mode of the monitor's shape). It checks every 10 s, asks for each size once,
  undoes a result smaller than before (`DISPLAY RESTORE`), and starts over when Desktop mode ends.
  `WSM_MATCH_MONITOR=0` turns it off. The window reporter reads the display mode about once a second and sends a new
  `S <w> <h> [menu bar height]` when it changed, so cropping, clamping and the menu bar follow. Log: `screen: ...` lines in
  `logs\window-stream.log`. If the virtual display offers no bigger mode, a maximized window still shows the Mac
  window centered in it.
- **Green button**: unchanged semantics (#150): Windows fullscreen on the monitor, Mac window sized to the runtime
  screen below the menu bar (now reliably, see 1.). If the Mac refuses, the picture is aspect-fitted (existing).
  macOS native fullscreen (own Space) is still detected and left (`leave_native_fullscreen`, Control+Command+F).
- Per-window capture (`wsm_winshot`) needs nothing: a size change already forces a whole frame (`FULL`/size change in
  the protocol), so slots follow resizes without stale frames.

## Multi-monitor / mixed DPI
Geometry is runtime points <-> Windows pixels via the global UI scale; fullscreen uses the monitor of the window
(`MonitorFromWindow`). The window-to-monitor mapping is unchanged; DPI changes no longer resize anything.

## Test / verify
Unit: `test_place` (guest: PLACE arguments, AX frame matching), `check_reporter.py` + `reporter_screen.js` (the
reporter, run under node with stub macOS APIs, reports a display mode change), `wsm_window_owner_tests` (owner and
modal rules), `wsm_window_offsets_tests` (per-window offsets), `wsm_winshot_protocol_tests` (PLACE command and
replies, `ax=` in HELLO), `wsm_winshot_client_tests` (PLACE against a fake helper: answer, refusal, timeout; Windows
only), `wsm_window_sync_tests` (planner convergence incl. inaccurate drags, min/max, bounded rounds; loop guard,
oscillation, refusal; letterbox; track limits). Live: after installing the build, press the green button on a
Safari window and check `logs\window-stream.log` for `place ...` lines and that no black bars remain; Snap
(Win+Left/Right, drag to a screen edge), Maximize (Win+Up or a title-bar double-click: the taskbar stays visible).
Not verified live in this change: the new build was not installed (the installed binaries were not replaced).
Not verified live either: the Accessibility path (no Mac was available; it was built for and checked on Linux only).
On a real system check `winshot: HELLO ... ax=granted` and the `via accessibility` lines in `logs\window-stream.log`.

## Sheets, dialogs and panels (owned windows)
A Mac window that opens as a sheet or dialog of another window of its app, or as a floating/modal panel, becomes an
**owned** Windows window of that window: always in front of it, no taskbar button of its own, minimized and restored
with it, and moved with it when the parent is dragged on Windows. Before, each was an unrelated top-level window
(Xcode Settings > Apple Accounts > sign in opened a second, unconnected window).
- Rule (`src/wsm-runtime/include/wsm/window_owner.hpp`, `tests/wsm_window_owner_tests.cpp`), decided once when the
  window appears: panels (window layer 1..19) belong to the app's normal window under their centre, else to its
  frontmost one; a normal-layer window belongs to another window of the app only if it lies inside it, has at most
  70% of its area and is centred on it horizontally (sheets and dialogs are; new document windows, cascaded and the
  same size, are not). Menus and toolbar popovers are never owned.
- Streamer: `GuestWin::owner_wid` -> `WindowDescriptor::parent_window_id`. When the parent goes away first, its owned
  windows are let go before it is destroyed (Windows destroys owned windows with their owner).
- Compositor: `CreateWindowExW` with the owner's HWND and no `WS_EX_APPWINDOW`; a later change goes through
  `GWLP_HWNDPARENT` (with a hide/show so the taskbar notices). Cycles are refused.
- A window that appeared without an owner is looked at again for 3 s (`owner::kLateOwnerMs`): a sheet can be listed
  before its parent.
- **Modal**: sheets, dialogs and modal panels (`owner::modal`: owned, layer 0 or 8; floating panels and inspectors
  are not) carry style flag bit 4. A press on their owner flashes them, beeps and focuses them, as Windows does for
  a modal dialog; that press and its release do not reach the Mac (which would ignore them anyway). The title bar
  still moves the owner.

## Window positions (per window)
Where a Windows window sits relative to its Mac window (host = runtime + offset) was one offset **per app**: moving
one Safari window changed it for all of them, and the others jumped the next time anything about them changed.
`src/wsm-runtime/include/wsm/window_offsets.hpp` (`tests/wsm_window_offsets_tests.cpp`) keeps one per window:
- a new window starts with its owner's offset (a sheet lines up with its window), else the app's;
- the app's offset is that of its window last moved or focused on Windows; menus and toolbar popovers use it;
- moving a window moves its owned windows with it (they take its offset);
- an app's first window is still placed inside the primary monitor's work area.
Not verified live (no Windows PC was available: compiled with MinGW only).

